/* GPU GE rasterizer: full GPU rendering with persistent framebuffers (see README.md).
 *
 * AI disclosure: original Vulkan backend (NOT a port of PPSSPP's GPU), written with
 * substantial assistance from an LLM (Anthropic Claude). It reproduces PSP/GE pixel rules
 * derived from PPSSPP's software renderer (via ge.c), so it is GPLv2+. See CREDITS.md.
 *
 * Architecture: ge.c keeps doing vertex decode + T&L + clipping + primitive acceptance
 * (the parts validated against PPSSPP), then hands SCREEN-SPACE primitives to this
 * backend through the GeGpuHooks seam. Every primitive renders on the GPU — there is no
 * software-rasterizer fallback; unmappable blend modes are approximated (see
 * build_state). GE framebuffers are PERSISTENT GPU images (color RGBA8 + shared D16
 * depth keyed by zbp): no guest-VRAM upload/readback per flush. Guest VRAM is read only
 * when a target is first created (or invalidated by a CPU write: movie decode, DMA),
 * and written only on the rare paths that genuinely consume it (CLUT load from VRAM,
 * target eviction). Presentation blits the GPU image directly to the swapchain.
 *
 * Batches accumulate across GE lists and are submitted only when something consumes the
 * target: a retarget, a present, self-sampling (render-to-texture feedback), buffer
 * exhaustion. A submit is GPU-only (record + submit + fence); there is no pixel
 * conversion on the CPU in the steady state.
 *
 * Faithfulness notes (vs ge.c, the reference):
 *  - Coverage: x/y pre-snapped to the PSP 28.4 grid; Vulkan rasterizes at pixel centers
 *    with a top-left fill rule, matching raster_tri's integer edges.
 *  - Interpolation: all varyings noperspective; u*rw, v*rw, rw interpolate affinely and
 *    divide per pixel, exactly like the software inner loop.
 *  - Culling: draw_prim already reorders vertices for cull mode/strip parity; raster_tri
 *    keeps positive-cross (clockwise in Vulkan's framebuffer convention), so front face
 *    is CLOCKWISE with back-face culling.
 *  - Textures decode through ge.c's own sampler (ge_decode_tex_rgba); CLUT/swizzle is
 *    reference-correct by construction. Render-to-texture binds the target image
 *    directly when the address/stride match (a snapshot copy for feedback loops).
 *  - Approximated (no software fallback): doubled DST-alpha blend factors (halved),
 *    min/max/absdiff blend equations (factors ignored / subtract), two distinct FIX
 *    constants (dst rounded to ZERO/ONE), partial-byte write masks (>= 0x80 disables
 *    the channel), ordered dithering (skipped), lines/points (1px quads, not DDA).
 *    Doubled SRC-alpha factors are exact (premultiplied in the shader).
 */
#include "ge_gpu.h"
#include "sdl3vk.h"

#define _CRT_SECURE_NO_WARNINGS
#include "../recomp.h"
#include "../ge_shared.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>   /* texture packs: FindFirstFileA, CreateDirectoryA */
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#define FB_W 512            /* full PSP framebuffer stride */
#define FB_H 272
#define DRAW_W 480          /* pixels the GE can actually write */
/* Internal resolution: every target (and its depth) is s_sc times the PSP size in each
 * direction; geometry, scissors and blits scale with it, while guest VRAM (readback/upload)
 * and texel addressing stay at 1x. SW/SH are the scaled image size. */
static int s_sc = 1;
#define SW ((uint32_t)(FB_W * s_sc))
#define SH ((uint32_t)(FB_H * s_sc))
#define MAX_VERTS  524288
#define MAX_BATCH  4096
#define MAX_PIPES  192
#define MAX_TEX    1024
#define MAX_TGT    8
#define MAX_DEP    4

static const uint32_t k_vert_spv[] =
#include "psp_vert.inc"
;
static const uint32_t k_frag_spv[] =
#include "psp_frag.inc"
;
static const uint32_t k_frag_dual_spv[] =   /* + the dual-source blend output (sdl3vk_dual_src) */
#include "psp_frag_dual.inc"
;

/* ---- captured vertex (must match psp.vert input layout) ------------------------------ */
typedef struct { float x, y, z, rw, u, v, fog; uint32_t rgba;
                 float px, py, pz, pw; } GpuVert;   /* p*: previous-frame clip position (pw 0: none) */

/* fragment push constants (must match psp.frag PC block) */
typedef struct { int32_t cfg[4]; float texenv[4]; float fogcol[4]; float texsize[4]; int32_t depal[4]; } PushPC;
enum { F_TEX = 1, F_RGBA = 2, F_DBL = 4, F_FOG = 8, F_PERSP = 16, F_CLEAR = 32,
       F_NEAREST = 64, F_SA2X = 128, F_SA2XI = 256, F_DEPAL = 512, F_STENCIL = 1024, F_LOWRES = 2048 };

typedef struct {
    uint8_t blend_on, srcf, dstf, eq;      /* VkBlendFactor / VkBlendOp values */
    uint8_t cull;                          /* VkCullModeFlagBits */
    uint8_t ztest, zwrite, zfunc;          /* VkCompareOp */
    uint8_t cmask;                         /* VkColorComponentFlags */
    uint8_t arepl;                         /* alpha = stencil value (texenv.w), not blended */
} PipeKey;

typedef struct {
    PipeKey key;
    int32_t sx, sy, sw, sh;                /* scissor rect */
    float   bconst[4];                     /* blend constants (FIX factors) */
    PushPC  pc;
    VkDescriptorSet dset;
    uint32_t first, count;
    int32_t draw;                          /* frame-interpolation draw id (-1: 2D / none) */
} Batch;

/* per-draw frame interpolation reprojection (psp.vert, instance-rate vertex attributes 5-10) */
typedef struct { float R[16]; float vs[4]; float vc[4]; } PushVS;
static VkBuffer s_fivs_buf; static VkDeviceMemory s_fivs_m;
static PushVS  *s_fivs_map;                /* instance buffer: 2 x (entry 0 = none, one per draw) */
static int      s_fivs_slot = 0, s_fivs_ci[2] = { -1, -1 };

typedef struct {
    uint64_t key, hash;                    /* state key + content hash; 0,0 = empty */
    VkImage img; VkDeviceMemory mem; VkImageView view; VkSampler smp;
    VkDescriptorSet set;
    int w, h;
    int pending;                           /* referenced by not-yet-submitted batches */
    uint64_t lru;
} TexEnt;

typedef struct { PipeKey key; VkPipeline pipe; int used; } PipeEnt;

/* shared depth buffer, keyed by guest zbuf placement */
typedef struct {
    int used;
    uint32_t zba, zstride;                 /* key: zbp & 0x1FFFFF, stride */
    VkImage img; VkDeviceMemory mem; VkImageView view;
    VkImageLayout layout;
} DepthEnt;

/* persistent GE render target */
typedef struct {
    int used;
    uint32_t fba, stride, fmt;             /* key: framebuffer addr (masked), stride px, psm */
    VkImage img; VkDeviceMemory mem; VkImageView view;
    VkImageLayout layout;
    VkDescriptorSet set_n, set_l;          /* sampled (nearest / linear) for RTT + blit src */
    DepthEnt *dep;
    VkFramebuffer fb;                      /* for (this color, this->dep) */
    int gpu_valid;                         /* GPU contents are the truth (newer than VRAM) */
    uint64_t lru;
    uint64_t render_gen;                   /* bumped per submit that rendered into this */
    uint64_t clean_gen;                    /* render_gen when guest VRAM last matched */
    uint32_t used_h;                       /* rows rendered since the last VRAM seed (0 = none) */
    int superseded;                        /* a newer target at the same address rendered since */
} Target;

/* Bytes of guest VRAM a target has actually rendered: only these rows can differ from VRAM.
 * (Using the full 272 rows made small effect buffers overlap textures stored right after them:
 * those draws took the readback path every frame.) */
static uint32_t tgt_len(const void *tp) {
    const Target *t = (const Target *)tp;
    return t->stride * t->used_h * (t->fmt == 3 ? 4u : 2u);
}
/* A target whose GPU contents are the current truth for its address range. */
static int tgt_live(const void *tp) {
    const Target *t = (const Target *)tp;
    return t->used && t->gpu_valid && !t->superseded;
}

/* ---- backend state -------------------------------------------------------------------- */
static int s_ready = 0;
static GeState  *s_ge;
static uint16_t *s_zbuf;

static VkPhysicalDevice s_pdev;
static VkDevice   s_dev;
static VkQueue    s_queue;
static VkCommandPool s_pool;
static VkCommandBuffer s_cmd;


static VkRenderPass s_rp;

static VkBuffer s_vbuf, s_xfer;            /* vertices; pixel transfer staging (1MB) */
static VkDeviceMemory s_vbuf_m, s_xfer_m;
static GpuVert *s_vmap;
/* Host copy of each vertex's y (same ring index as s_vmap): submit_pending scans it for the rows a
 * batch touched. Reading s_vmap itself is a read of write-combined GPU-mapped memory -- very slow,
 * and it was most of the GE time in sprite-heavy scenes. */
static float s_vy[MAX_VERTS];
static void    *s_xfer_map;

static VkDescriptorSetLayout s_dlayout;
static VkDescriptorPool s_dpool_tex, s_dpool_fix;
static VkPipelineLayout s_playout;
static VkShaderModule s_vs, s_fs;

static TexEnt  s_tex[MAX_TEX];
static int     s_tex_n = 0;
static VkImage s_white; static VkDeviceMemory s_white_mem;
static VkImageView s_white_view; static VkSampler s_white_smp;
static VkDescriptorSet s_white_set;

/* snapshot copy of a target for self-sampling (feedback) draws */
static VkImage s_snapimg; static VkDeviceMemory s_snapimg_mem;
static VkImageView s_snap_view; static VkImageLayout s_snap_layout;
static VkSampler s_smp_n, s_smp_l;         /* shared nearest/linear samplers (clamp) */
static VkDescriptorSet s_snap_n, s_snap_l;
static Target *s_snap_src = NULL;          /* what the snapshot currently holds */

/* Palettes for "depal" draws (a render target sampled as a CLUT16/CLUT32 texture): each
 * row of this image holds one decoded palette (entry i at x = i), bound as set 1. Rows are
 * handed out in a ring so pending batches keep the palette they were built with. */
#define CLUT_W    1024
#define CLUT_ROWS 64
static VkImage s_clutimg; static VkDeviceMemory s_clutimg_mem;
static VkImageView s_clut_view; static VkImageLayout s_clut_layout;
static VkDescriptorSet s_clut_set;
static int s_clut_row = -1;                /* row holding the palette below */
static uint64_t s_clut_row_hash = 0;
static unsigned long s_cnt_depal = 0;
/* Readbacks drain the GPU, so the stats line lists which call sites (source lines) caused them
 * in each 5 s window. */
#define RB_SITES 16
static struct { int line; unsigned long n; } s_rb_site[RB_SITES];
static uint64_t s_snap_srcgen = 0;

static PipeEnt s_pipes[MAX_PIPES];
static int s_pipe_n = 0;

static Target   s_tgts[MAX_TGT];
static DepthEnt s_deps[MAX_DEP];
static Target  *s_cur = NULL;              /* target of the pending batches */
static uint64_t s_lru = 1;

static Batch    s_batch[MAX_BATCH];
static uint32_t s_nbatch = 0, s_nverts = 0;

/* ---- frame interpolation: per-frame recording ----------------------------------------------
 * With interpolation on, every 3D GE draw gets an entry (its model->clip matrix, camera matrix,
 * viewport and a match key) and every GPU submission of the frame is logged (target + batches).
 * At the frame's end the log is replayed into shadow images with each draw's vertices moved
 * halfway to where the previous frame had them (see fi_replay). */
#define FI_MAX_DRAWS 8192
#define FI_MAX_OPS   2048
#define FI_MAX_BATCH 32768
#define FI_HASH      16384                 /* power of two, > 2 * FI_MAX_DRAWS */
typedef struct { float m[16], pv[16], vp[6], off[2]; uint32_t key[5], occ; int has_prev; } FiDraw;
typedef struct { uint32_t k[6]; int idx; } FiSlot;       /* (key, occurrence) -> draw */
typedef struct { uint32_t k[5]; uint32_t n; } FiOcc;     /* key -> occurrences so far */
typedef struct {
    FiDraw d[FI_MAX_DRAWS]; int nd;
    FiSlot h[FI_HASH];
    FiOcc  o[FI_HASH];
} FiFrame;
enum { FI_OP_RENDER, FI_OP_SNAP };
typedef struct { int type, tgt; uint32_t b0, nb; } FiOp;

static int      s_fi_on = 0;               /* interpolation enabled (graphics.cfg / SR_INTERP) */
static int      s_fi_mem = 0;              /* recording buffers allocated */
void gegpu_interp_set(int on);
static FiFrame *s_fi[2];                   /* [s_fi_cur] = frame being recorded, other = previous */
static int      s_fi_cur = 0;
static int      s_fi_ok = 0;               /* the frame being recorded can be replayed */
static int      s_fi_prev_ok = 0;          /* the previous frame's draw table is usable */
static int32_t  s_fi_draw = -1;            /* draw id for batches appended now */
static FiOp     s_fi_ops[FI_MAX_OPS];  static int s_fi_nops = 0;
static Batch   *s_fi_b;                    /* FI_MAX_BATCH batches logged this frame */
static uint32_t s_fi_nb = 0;
static unsigned long s_cnt_interp = 0, s_cnt_interp_skip = 0;
static unsigned long s_fi_stat[2][3];      /* [skinned][matched, camera only, as is] draws replayed */
static void fi_invalidate(void) { s_fi_ok = 0; }
static int  s_draw_has_prev = 0;           /* current draw: vertices carry previous positions */
static int  fi_seed(int ti);               /* copy a target into its shadow before first use */
static int  s_fi_seeded[MAX_TGT];                /* per target slot: shadow seeded this frame */

static int s_log = 0;
static unsigned long s_cnt_submit = 0, s_cnt_tri = 0, s_cnt_spr = 0, s_cnt_line = 0;
static unsigned long s_cnt_present_gpu = 0, s_cnt_present_cpu = 0, s_cnt_rtt = 0;
static unsigned long s_cnt_readback = 0, s_cnt_upload = 0, s_cnt_dirty = 0;
static unsigned long s_cnt_snap = 0, s_cnt_texup = 0, s_cnt_xferblit = 0;

static uint32_t s_texscratch[512 * 512];
static uint32_t s_pxscratch[FB_W * FB_H];

#define VKC(expr) do { VkResult vr_ = (expr); if (vr_ != VK_SUCCESS) { \
    fprintf(stderr, "gegpu: %s failed: %d\n", #expr, (int)vr_); return 0; } } while (0)

/* ---- small helpers -------------------------------------------------------------------- */

static uint32_t find_mem(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s_pdev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static int make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *buf,
                       VkDeviceMemory *mem, void **map) {
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = size; bci.usage = usage;
    VKC(vkCreateBuffer(s_dev, &bci, NULL, buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(s_dev, *buf, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem(mr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VKC(vkAllocateMemory(s_dev, &mai, NULL, mem));
    VKC(vkBindBufferMemory(s_dev, *buf, *mem, 0));
    if (map) VKC(vkMapMemory(s_dev, *mem, 0, VK_WHOLE_SIZE, 0, map));
    return 1;
}

static int make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                      VkImage *img, VkDeviceMemory *mem) {
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType = VK_IMAGE_TYPE_2D; ici.format = fmt;
    ici.extent.width = w; ici.extent.height = h; ici.extent.depth = 1;
    ici.mipLevels = 1; ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT; ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage; ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKC(vkCreateImage(s_dev, &ici, NULL, img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(s_dev, *img, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VKC(vkAllocateMemory(s_dev, &mai, NULL, mem));
    VKC(vkBindImageMemory(s_dev, *img, *mem, 0));
    return 1;
}

static int make_view(VkImage img, VkFormat fmt, VkImageAspectFlags aspect, VkImageView *view) {
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vci.image = img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = fmt;
    vci.subresourceRange.aspectMask = aspect;
    vci.subresourceRange.levelCount = 1; vci.subresourceRange.layerCount = 1;
    VKC(vkCreateImageView(s_dev, &vci, NULL, view));
    return 1;
}

/* Transition an image whose layout we track to `want` (full barrier; correctness over
 * fine-grained sync — these happen a handful of times per frame). */
static void to_layout(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                      VkImageLayout *cur, VkImageLayout want) {
    if (*cur == want) return;
    VkImageMemoryBarrier mb = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    mb.oldLayout = *cur; mb.newLayout = want;
    mb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mb.image = img;
    mb.subresourceRange.aspectMask = aspect;
    mb.subresourceRange.levelCount = 1;
    mb.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &mb);
    *cur = want;
}

/* Before every render pass: everything written so far (the previous passes' depth and color,
 * copies, uploads) is visible to it. Layout changes carry their own barrier, but the depth
 * buffer never changes layout between passes and a finished target is sampled in the same
 * layout it was left in, so without this nothing orders those. NVIDIA got away with it; on AMD
 * passes overlap and read stale depth / color in tiles (issue #9: flickering black squares). */
static void pass_barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
}

/* Host time spent in a few hot paths, reported with the 5 s stats line (microseconds). */
static uint64_t s_t_wait, s_t_texdec, s_t_readback, s_t_upload;
static unsigned long s_n_wait;
static uint64_t now_us(void) {
    struct timespec ts; timespec_get(&ts, TIME_UTC);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)(ts.tv_nsec / 1000);
}

/* Command buffers. Work is submitted without waiting: the single queue executes submissions
 * in order and every layout change is an ALL_COMMANDS barrier, so GPU-side dependencies hold
 * across submissions. The CPU only waits when it needs results (readback, gpu_idle) or before
 * reusing a command buffer, staging range or vertex range the GPU may still be reading. (Each
 * draw flush used to wait for the GPU: ~8 round trips per frame, over a quarter of the frame
 * time at 4x resolution, which dropped frames and starved the audio in fights.) */
#define CMD_RING 32
static VkCommandBuffer s_cmds[CMD_RING];
static VkFence  s_fences[CMD_RING];
static int      s_inflight[CMD_RING];
static int      s_ci = 0;
static uint64_t s_sub_n = 0;               /* submissions so far: number n used slot (n - 1) % CMD_RING */

static int cmd_begin(void) {
    s_cmd = s_cmds[s_ci];
    if (s_inflight[s_ci]) {
        const uint64_t t0 = now_us();
        VKC(vkWaitForFences(s_dev, 1, &s_fences[s_ci], VK_TRUE, UINT64_MAX));
        VKC(vkResetFences(s_dev, 1, &s_fences[s_ci]));
        s_inflight[s_ci] = 0;
        s_t_wait += now_us() - t0; s_n_wait++;
    }
    vkResetCommandBuffer(s_cmd, 0);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKC(vkBeginCommandBuffer(s_cmd, &bi));
    return 1;
}

/* Submit the command buffer begun by cmd_begin without waiting for it. */
static int cmd_submit(void) {
    VKC(vkEndCommandBuffer(s_cmd));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &s_cmd;
    VKC(vkQueueSubmit(s_queue, 1, &si, s_fences[s_ci]));
    s_inflight[s_ci] = 1;
    s_ci = (s_ci + 1) % CMD_RING;
    s_sub_n++;
    return 1;
}

/* Has the GPU finished submission n (and so everything before it)? */
static int sub_done(uint64_t n) {
    if (!n || s_sub_n - n >= CMD_RING) return 1;       /* its slot was used again: waited for */
    const int i = (int)((n - 1) % CMD_RING);
    return !s_inflight[i] || vkGetFenceStatus(s_dev, s_fences[i]) == VK_SUCCESS;
}

/* Wait until the GPU has finished everything submitted so far. */
static void gpu_idle(void) {
    const uint64_t t0 = now_us();
    vkQueueWaitIdle(s_queue);
    s_t_wait += now_us() - t0; s_n_wait++;
}

/* Submit and wait: only where the CPU reads the results (readback into guest VRAM). */
static int cmd_submit_wait(void) {
    if (!cmd_submit()) return 0;
    gpu_idle();
    return 1;
}

/* Upload staging: a ring in one host-visible buffer. Every range is consumed by the submission
 * recorded right after it is filled; when the ring wraps, the GPU is drained first so no pending
 * copy still reads the range being overwritten. */
#define UP_SIZE (32u << 20)
static VkBuffer s_up; static VkDeviceMemory s_up_m; static uint8_t *s_up_map;
static uint32_t s_up_off = 0;
static uint32_t up_alloc(uint32_t n) {
    n = (n + 255u) & ~255u;
    if (s_up_off + n > UP_SIZE) { gpu_idle(); s_up_off = 0; }
    const uint32_t o = s_up_off;
    s_up_off += n;
    return o;
}

/* ---- guest framebuffer <-> RGBA8 (must match ge.c unpack_color / pack_fb exactly) ----- */

static uint32_t fb_unpack(uint32_t raw, uint32_t fmt) {
    uint32_t r, g, b, a;
    switch (fmt & 3) {
        case 0: r=(raw&0x1F)*255/31; g=((raw>>5)&0x3F)*255/63; b=((raw>>11)&0x1F)*255/31; a=255; break;
        case 1: r=(raw&0x1F)*255/31; g=((raw>>5)&0x1F)*255/31; b=((raw>>10)&0x1F)*255/31; a=(raw&0x8000)?255:0; break;
        case 2: r=(raw&0xF)*17; g=((raw>>4)&0xF)*17; b=((raw>>8)&0xF)*17; a=((raw>>12)&0xF)*17; break;
        default: return raw;
    }
    return r | (g << 8) | (b << 16) | (a << 24);
}

static uint32_t fb_pack(uint32_t px, uint32_t fmt) {
    uint32_t r = px & 0xFF, g = (px >> 8) & 0xFF, b = (px >> 16) & 0xFF, a = px >> 24;
    switch (fmt & 3) {
        case 0: return ((r>>3)&0x1F) | (((g>>2)&0x3F)<<5) | (((b>>3)&0x1F)<<11);
        case 1: return ((r>>3)&0x1F) | (((g>>3)&0x1F)<<5) | (((b>>3)&0x1F)<<10) | (a>=128?0x8000u:0);
        case 2: return ((r>>4)&0xF) | (((g>>4)&0xF)<<4) | (((b>>4)&0xF)<<8) | (((a>>4)&0xF)<<12);
        default: return px;
    }
}

/* ---- pipelines ------------------------------------------------------------------------ */

static VkPipeline pipe_create(const PipeKey *k) {
    VkPipelineShaderStageCreateInfo st[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
    };
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;   st[0].module = s_vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = s_fs; st[1].pName = "main";

    VkVertexInputBindingDescription bind[2] = { { 0, sizeof(GpuVert), VK_VERTEX_INPUT_RATE_VERTEX },
                                                { 1, sizeof(PushVS), VK_VERTEX_INPUT_RATE_INSTANCE } };
    VkVertexInputAttributeDescription at[11] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 },
        { 1, 0, VK_FORMAT_R32G32_SFLOAT,       16 },
        { 2, 0, VK_FORMAT_R32_SFLOAT,          24 },
        { 3, 0, VK_FORMAT_R8G8B8A8_UNORM,      28 },
        { 4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 32 },
        { 5, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0 },  { 6, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 16 },
        { 7, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 32 }, { 8, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 48 },
        { 9, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 64 }, { 10, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 80 },
    };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 2;    vi.pVertexBindingDescriptions = bind;
    vi.vertexAttributeDescriptionCount = 11; vi.pVertexAttributeDescriptions = at;

    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = k->cull;
    /* raster_tri keeps POSITIVE cross product in y-down screen coords; Vulkan's signed
     * area has the opposite sign convention, so those triangles are Vulkan-"clockwise". */
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = k->ztest;
    ds.depthWriteEnable = k->zwrite;
    ds.depthCompareOp = (VkCompareOp)k->zfunc;

    VkPipelineColorBlendAttachmentState ba = {0};
    ba.blendEnable = k->blend_on;
    ba.srcColorBlendFactor = (VkBlendFactor)k->srcf;
    ba.dstColorBlendFactor = (VkBlendFactor)k->dstf;
    ba.colorBlendOp = (VkBlendOp)k->eq;
    /* PSP: dst alpha = clamp(sa + da); stencil writes: arepl 1 = the shader's alpha is the
     * stencil value (blending off), 2 = a stencil value of 0 on a blended draw (the colour blend
     * still needs the fragment's alpha, so the alpha result is forced to 0 by the factors) */
    ba.srcAlphaBlendFactor = k->arepl == 2 ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
    ba.dstAlphaBlendFactor = k->arepl ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = k->cmask;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &ba;

    VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                             VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    VkPipelineDynamicStateCreateInfo dn = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dn.dynamicStateCount = 3; dn.pDynamicStates = dyn;

    VkGraphicsPipelineCreateInfo pci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    pci.stageCount = 2; pci.pStages = st;
    pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vp; pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms; pci.pDepthStencilState = &ds;
    pci.pColorBlendState = &cb; pci.pDynamicState = &dn;
    pci.layout = s_playout; pci.renderPass = s_rp;

    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(s_dev, VK_NULL_HANDLE, 1, &pci, NULL, &p);
    if (r != VK_SUCCESS) fprintf(stderr, "gegpu: pipeline create failed: %d\n", (int)r);
    return p;
}

static VkPipeline pipe_get(const PipeKey *k) {
    for (int i = 0; i < s_pipe_n; i++)
        if (!memcmp(&s_pipes[i].key, k, sizeof(*k))) return s_pipes[i].pipe;
    if (s_pipe_n >= MAX_PIPES) return VK_NULL_HANDLE;
    VkPipeline p = pipe_create(k);
    if (!p) return VK_NULL_HANDLE;
    s_pipes[s_pipe_n].key = *k; s_pipes[s_pipe_n].pipe = p; s_pipe_n++;
    return p;
}

/* ---- descriptors ------------------------------------------------------------------------ */

static VkDescriptorSet make_descriptor(VkImageView view, VkSampler smp, VkDescriptorPool pool) {
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = pool; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_dlayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(s_dev, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorImageInfo dii = { smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wr.dstSet = set; wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &dii;
    vkUpdateDescriptorSets(s_dev, 1, &wr, 0, NULL);
    return set;
}

/* ---- batch submission (GPU only, no VRAM I/O) ------------------------------------------- */

static uint32_t s_flushgen = 1;            /* bumped per submit: invalidates state template */

static void batches_reset(void) {
    s_nbatch = 0;            /* s_nverts keeps growing: the vertex buffer is a ring (ensure_room) */
    s_flushgen++;
    for (int i = 0; i < s_tex_n; i++) s_tex[i].pending = 0;
}

/* Render all pending batches into s_cur. Leaves the color image SHADER_READ_ONLY. */
static int submit_pending(void) {
    if (!s_nbatch || !s_cur) { if (s_nbatch == 0) batches_reset(); return 1; }
    Target *t = s_cur;
    if (!cmd_begin()) { batches_reset(); return 0; }
    /* interpolation: before this frame first draws into the target, keep its image as it was
     * (the replay must start from the same content the real frame started from: trails and
     * afterimages blend the previous frame) */
    if (s_fi_on && s_fi_ok && !fi_seed((int)(t - s_tgts))) fi_invalidate();

    to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    to_layout(s_cmd, t->dep->img, VK_IMAGE_ASPECT_DEPTH_BIT, &t->dep->layout,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = s_rp; rbi.framebuffer = t->fb;
    rbi.renderArea.extent.width = SW; rbi.renderArea.extent.height = SH;
    pass_barrier(s_cmd);
    vkCmdBeginRenderPass(s_cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp = { 0, 0, (float)SW, (float)SH, 0.0f, 1.0f };
    vkCmdSetViewport(s_cmd, 0, 1, &vp);
    VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(s_cmd, 0, 1, &s_vbuf, &zero);
    vkCmdBindVertexBuffers(s_cmd, 1, 1, &s_fivs_buf, &zero);   /* entry 0: no reprojection */

    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 1, 1, &s_clut_set, 0, NULL);
    if (s_fi_on && s_fi_ok) {              /* log this submission for the interpolated replay */
        if (s_fi_nops < FI_MAX_OPS && s_fi_nb + s_nbatch <= FI_MAX_BATCH) {
            FiOp *op = &s_fi_ops[s_fi_nops++];
            op->type = FI_OP_RENDER; op->tgt = (int)(t - s_tgts); op->b0 = s_fi_nb; op->nb = s_nbatch;
            memcpy(&s_fi_b[s_fi_nb], s_batch, s_nbatch * sizeof(Batch));
            s_fi_nb += s_nbatch;
        } else fi_invalidate();
    }
    VkPipeline cur = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < s_nbatch; i++) {
        Batch *b = &s_batch[i];
        VkPipeline p = pipe_get(&b->key);
        if (!p) continue;
        if (p != cur) { vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p); cur = p; }
        VkRect2D sc = { { b->sx * s_sc, b->sy * s_sc }, { (uint32_t)(b->sw * s_sc), (uint32_t)(b->sh * s_sc) } };
        vkCmdSetScissor(s_cmd, 0, 1, &sc);
        vkCmdSetBlendConstants(s_cmd, b->bconst);
        vkCmdPushConstants(s_cmd, s_playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(b->pc), &b->pc);
        vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 0, 1, &b->dset, 0, NULL);
        vkCmdDraw(s_cmd, b->count, 1, b->first, 0);
    }
    vkCmdEndRenderPass(s_cmd);
    /* render pass final layouts (see init): color -> SHADER_READ_ONLY, depth stays */
    t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    int ok = cmd_submit();
    t->gpu_valid = 1;
    t->render_gen++;
    s_cnt_submit++;
    /* rows these draws can have touched: lowest vertex, clamped to the scissor */
    for (uint32_t i = 0; i < s_nbatch; i++) {
        const Batch *b = &s_batch[i];
        float my = 0.0f;
        for (uint32_t v = b->first; v < b->first + b->count; v++)
            if (s_vy[v] > my) my = s_vy[v];
        uint32_t bh = my >= (float)FB_H ? FB_H : (uint32_t)ceilf(my);
        const uint32_t lim = (uint32_t)(b->sy + b->sh);
        if (bh > lim) bh = lim;
        if (bh > t->used_h) t->used_h = bh;
    }
    /* the newest rendering at an address wins over other formats' targets there */
    t->superseded = 0;
    for (int i = 0; i < MAX_TGT; i++)
        if (&s_tgts[i] != t && s_tgts[i].used && s_tgts[i].fba == t->fba) s_tgts[i].superseded = 1;
    if (s_log)
        fprintf(stderr, "GEGPU submit #%lu batches=%u verts=%u tgt=0x%08x/%u fmt=%u\n",
                s_cnt_submit, s_nbatch, s_nverts, t->fba, t->stride, t->fmt);
    batches_reset();
    return ok;
}

static void stats_tick(void) {
    static unsigned long last_ms = 0;
    unsigned long now = (unsigned long)(clock() * 1000ull / CLOCKS_PER_SEC);
    if (now - last_ms < 5000) return;
    last_ms = now;
    { extern void sr_audio_report(void); sr_audio_report(); }   /* sound gaps, if any (#32) */
    fprintf(stderr, "GEGPU stats: submits=%lu tris=%lu spr=%lu lines=%lu rtt=%lu snap=%lu "
            "present[gpu=%lu cpu=%lu] upload=%lu readback=%lu texup=%lu dirty=%lu xferblit=%lu depal=%lu interp=%lu/%lu pipes=%d texs=%d\n",
            s_cnt_submit, s_cnt_tri, s_cnt_spr, s_cnt_line, s_cnt_rtt, s_cnt_snap,
            s_cnt_present_gpu, s_cnt_present_cpu, s_cnt_upload, s_cnt_readback, s_cnt_texup,
            s_cnt_dirty, s_cnt_xferblit, s_cnt_depal, s_cnt_interp, s_cnt_interp_skip, s_pipe_n, s_tex_n);
    fprintf(stderr, "GEGPU time (5 s): gpu waits %lu = %.0f ms, tex decode %.0f ms, readback %.0f ms, upload %.0f ms\n",
            s_n_wait, s_t_wait / 1000.0, s_t_texdec / 1000.0, s_t_readback / 1000.0, s_t_upload / 1000.0);
    s_n_wait = 0; s_t_wait = s_t_texdec = s_t_readback = s_t_upload = 0;
    if (s_fi_stat[0][0] + s_fi_stat[0][1] + s_fi_stat[0][2] + s_fi_stat[1][0] + s_fi_stat[1][1] + s_fi_stat[1][2]) {
        fprintf(stderr, "GEGPU interp draws (5 s): rigid matched %lu camera %lu as-is %lu | skinned matched %lu camera %lu as-is %lu\n",
                s_fi_stat[0][0], s_fi_stat[0][1], s_fi_stat[0][2], s_fi_stat[1][0], s_fi_stat[1][1], s_fi_stat[1][2]);
        memset(s_fi_stat, 0, sizeof(s_fi_stat));
    }
    if (s_rb_site[0].line) {
        fprintf(stderr, "GEGPU readbacks by site (5 s):");
        for (int i = 0; i < RB_SITES && s_rb_site[i].line; i++)
            fprintf(stderr, " L%d=%lu", s_rb_site[i].line, s_rb_site[i].n);
        fprintf(stderr, "\n");
        memset(s_rb_site, 0, sizeof(s_rb_site));
    }
}

/* ---- targets ----------------------------------------------------------------------------- */

static int target_readback_impl(Target *t);
static int target_upload_impl(Target *t);
static int target_readback_at(Target *t, int line) {
    if (t && t->gpu_valid && t->clean_gen != t->render_gen)
        for (int i = 0; i < RB_SITES; i++)
            if (s_rb_site[i].line == line || !s_rb_site[i].line) { s_rb_site[i].line = line; s_rb_site[i].n++; break; }
    const uint64_t t0 = now_us(); int r = target_readback_impl(t); s_t_readback += now_us() - t0; return r;
}
#define target_readback(t) target_readback_at((t), __LINE__)
static int target_upload(Target *t) {
    const uint64_t t0 = now_us(); int r = target_upload_impl(t); s_t_upload += now_us() - t0; return r;
}

/* 1x staging image between a scaled target and guest VRAM (render scale > 1 only). */
static VkImage s_rsimg; static VkDeviceMemory s_rsimg_mem;
static VkImageLayout s_rs_layout = VK_IMAGE_LAYOUT_UNDEFINED;

/* Record a nearest-filtered blit between a scaled target image and the 1x staging image
 * (down = target -> staging). Leaves the source TRANSFER_SRC and the destination
 * TRANSFER_DST. */
static void rs_blit(Target *t, int down) {
    VkImage src = down ? t->img : s_rsimg, dst = down ? s_rsimg : t->img;
    VkImageLayout *sl = down ? &t->layout : &s_rs_layout, *dl = down ? &s_rs_layout : &t->layout;
    to_layout(s_cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, sl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(s_cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, dl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit bl = {0};
    bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bl.srcSubresource.layerCount = 1;
    bl.dstSubresource = bl.srcSubresource;
    bl.srcOffsets[1].x = (int32_t)(down ? SW : FB_W); bl.srcOffsets[1].y = (int32_t)(down ? SH : FB_H);
    bl.srcOffsets[1].z = 1;
    bl.dstOffsets[1].x = (int32_t)(down ? FB_W : SW); bl.dstOffsets[1].y = (int32_t)(down ? FB_H : SH);
    bl.dstOffsets[1].z = 1;
    vkCmdBlitImage(s_cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
}

/* Write the target's GPU contents back to guest VRAM (eviction, CLUT-from-VRAM). */
static int target_readback_impl(Target *t) {
    if (!t->gpu_valid) return 1;
    if (t == s_cur && s_nbatch) submit_pending();
    if (t->clean_gen == t->render_gen) return 1;   /* VRAM already current */
    if (!cmd_begin()) return 0;
    VkImage from = t->img;
    if (s_sc > 1) {
        rs_blit(t, 1);
        to_layout(s_cmd, s_rsimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_rs_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        from = s_rsimg;
    } else {
        to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }
    VkBufferImageCopy c = {0};
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = FB_W; c.imageExtent.height = FB_H; c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(s_cmd, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_xfer, 1, &c);
    if (!cmd_submit_wait()) return 0;
    const uint32_t *src = (const uint32_t *)s_xfer_map;
    uint32_t wb = t->stride < DRAW_W ? t->stride : DRAW_W;
    for (uint32_t y = 0; y < t->used_h && y < FB_H; y++) {   /* rows below were never rendered */
        if (t->fmt == 3) {
            memcpy((uint32_t *)SR_HOST((0x04000000u | t->fba) + y * t->stride * 4),
                   src + y * FB_W, wb * 4);
        } else {
            uint16_t *dst = (uint16_t *)SR_HOST((0x04000000u | t->fba) + y * t->stride * 2);
            for (uint32_t x = 0; x < wb; x++) dst[x] = (uint16_t)fb_pack(src[y * FB_W + x], t->fmt);
        }
    }
    t->clean_gen = t->render_gen;
    s_cnt_readback++;
    return 1;
}

/* Fill the target's color image from guest VRAM (creation / CPU-dirty reacquire). */
static int target_upload_impl(Target *t) {
    uint32_t *dst = s_pxscratch;
    for (uint32_t y = 0; y < FB_H; y++) {
        if (t->fmt == 3) {
            memcpy(dst + y * FB_W, (const uint32_t *)SR_HOST((0x04000000u | t->fba) + y * t->stride * 4),
                   t->stride * 4);
        } else {
            const uint16_t *src = (const uint16_t *)SR_HOST((0x04000000u | t->fba) + y * t->stride * 2);
            for (uint32_t x = 0; x < t->stride; x++) dst[y * FB_W + x] = fb_unpack(src[x], t->fmt);
        }
        for (uint32_t x = t->stride; x < FB_W; x++) dst[y * FB_W + x] = 0;
    }
    const uint32_t uo = up_alloc(FB_W * FB_H * 4);
    memcpy(s_up_map + uo, s_pxscratch, FB_W * FB_H * 4);
    if (!cmd_begin()) return 0;
    VkImage to = s_sc > 1 ? s_rsimg : t->img;
    to_layout(s_cmd, to, VK_IMAGE_ASPECT_COLOR_BIT, s_sc > 1 ? &s_rs_layout : &t->layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c = {0};
    c.bufferOffset = uo;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = FB_W; c.imageExtent.height = FB_H; c.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_cmd, s_up, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    if (s_sc > 1) rs_blit(t, 0);             /* 1x VRAM image -> scaled target */
    to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!cmd_submit()) return 0;
    t->gpu_valid = 1;
    t->render_gen++;                       /* image content changed (snapshot reuse check) */
    t->clean_gen = t->render_gen;          /* VRAM is the source: in sync by definition */
    t->used_h = 0;                         /* nothing newer than VRAM yet */
    s_cnt_upload++;
    return 1;
}

static void target_destroy(Target *t) {
    if (!t->used) return;
    gpu_idle();                            /* in-flight submissions may still use its image */
    fi_invalidate();                       /* logged submissions refer to targets by slot */
    if (s_snap_src == t) s_snap_src = NULL;
    if (t->fb) vkDestroyFramebuffer(s_dev, t->fb, NULL);
    if (t->set_n) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &t->set_n);
    if (t->set_l) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &t->set_l);
    if (t->view) vkDestroyImageView(s_dev, t->view, NULL);
    if (t->img) vkDestroyImage(s_dev, t->img, NULL);
    if (t->mem) vkFreeMemory(s_dev, t->mem, NULL);
    memset(t, 0, sizeof(*t));
}

static DepthEnt *depth_acquire(uint32_t zba, uint32_t zstride) {
    for (int i = 0; i < MAX_DEP; i++)
        if (s_deps[i].used && s_deps[i].zba == zba && s_deps[i].zstride == zstride)
            return &s_deps[i];
    DepthEnt *d = NULL;
    for (int i = 0; i < MAX_DEP; i++) if (!s_deps[i].used) { d = &s_deps[i]; break; }
    if (!d) {   /* evict slot 0 arbitrarily (depth contents are transient frame data) */
        vkDeviceWaitIdle(s_dev);
        d = &s_deps[0];
        vkDestroyImageView(s_dev, d->view, NULL);
        vkDestroyImage(s_dev, d->img, NULL);
        vkFreeMemory(s_dev, d->mem, NULL);
        /* targets holding this depth must drop their framebuffers */
        for (int i = 0; i < MAX_TGT; i++)
            if (s_tgts[i].used && s_tgts[i].dep == d) {
                vkDestroyFramebuffer(s_dev, s_tgts[i].fb, NULL);
                s_tgts[i].fb = VK_NULL_HANDLE; s_tgts[i].dep = NULL;
            }
        memset(d, 0, sizeof(*d));
    }
    if (!make_image(SW, SH, VK_FORMAT_D16_UNORM,
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    &d->img, &d->mem)) return NULL;
    if (!make_view(d->img, VK_FORMAT_D16_UNORM, VK_IMAGE_ASPECT_DEPTH_BIT, &d->view)) return NULL;
    d->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    d->zba = zba; d->zstride = zstride; d->used = 1;
    /* initialize from the (CPU) software z-buffer once — games clear depth before use,
     * this just avoids garbage on the very first frame */
    const uint32_t uo = up_alloc(FB_W * FB_H * 2);
    memcpy(s_up_map + uo, s_zbuf, FB_W * FB_H * 2);
    if (cmd_begin()) {
        to_layout(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, &d->layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy c = {0};
        c.bufferOffset = uo;
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = FB_W; c.imageExtent.height = FB_H; c.imageExtent.depth = 1;
        if (s_sc == 1) {
            vkCmdCopyBufferToImage(s_cmd, s_up, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        } else {                           /* scaled depth has no 1x source: start cleared */
            VkClearDepthStencilValue z0 = { 0.0f, 0 };
            VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
            vkCmdClearDepthStencilImage(s_cmd, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z0, 1, &rng);
        }
        to_layout(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, &d->layout,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        cmd_submit();
    }
    return d;
}

static Target *target_acquire(void) {
    uint32_t fba = s_ge->fbp & 0x001FFFFFu;
    uint32_t stride = s_ge->fbw ? s_ge->fbw : 512;
    if (stride > 512) stride = 512;
    uint32_t fmt = s_ge->fbfmt & 3;
    uint32_t zba = s_ge->zbp & 0x001FFFFFu;
    uint32_t zstride = s_ge->zbw ? s_ge->zbw : stride;
    if (zstride > 512) zstride = 512;

    /* One target per (address, stride, format). Effects reuse small scratch buffers in two
     * formats alternately (the Overdive jump flips 0x154000 between 4444/64 and 5551/128 up
     * to 20 times a second); converting through guest VRAM on every flip (readback, destroy,
     * re-create, upload) stalled the game and broke up the audio. The other format's target
     * is kept and marked superseded once this one renders. SR_GPU_REINTERPRET_COPY=1 restores
     * the VRAM round trip for games that really read one format's pixels as another. */
    static int reint_copy = -1;
    if (reint_copy < 0) { const char *e = getenv("SR_GPU_REINTERPRET_COPY"); reint_copy = e && e[0] == '1'; }
    Target *t = NULL;
    for (int i = 0; i < MAX_TGT; i++)
        if (s_tgts[i].used && s_tgts[i].fba == fba && s_tgts[i].stride == stride && s_tgts[i].fmt == fmt) {
            t = &s_tgts[i]; break;
        }
    if (!t && reint_copy)
        for (int i = 0; i < MAX_TGT; i++)
            if (s_tgts[i].used && s_tgts[i].fba == fba) { t = &s_tgts[i]; break; }

    if (t && (t->stride != stride || t->fmt != fmt)) {
        /* same address reinterpreted: preserve pixels through VRAM */
        static int nlog = 0;
        if (nlog < 30) {
            nlog++;
            fprintf(stderr, "GEGPU reinterpret: fba=%06x stride %u->%u fmt %u->%u (dirty=%d)\n",
                    (unsigned)fba, (unsigned)t->stride, (unsigned)stride, (unsigned)t->fmt, (unsigned)fmt,
                    t->gpu_valid && t->clean_gen != t->render_gen);
        }
        target_readback(t);
        if (t == s_cur) { submit_pending(); s_cur = NULL; }
        target_destroy(t);
        t = NULL;
    }

    if (!t) {
        for (int i = 0; i < MAX_TGT; i++) if (!s_tgts[i].used) { t = &s_tgts[i]; break; }
        if (!t) {   /* LRU eviction, preserving contents */
            Target *old = NULL;
            for (int i = 0; i < MAX_TGT; i++)
                if (s_tgts[i].used && (!old || s_tgts[i].lru < old->lru) && &s_tgts[i] != s_cur)
                    old = &s_tgts[i];
            target_readback(old);
            if (old == s_cur) { submit_pending(); s_cur = NULL; }
            target_destroy(old);
            t = old;
        }
        memset(t, 0, sizeof(*t));
        t->fba = fba; t->stride = stride; t->fmt = fmt; t->used = 1;
        t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!make_image(SW, SH, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        &t->img, &t->mem)) { t->used = 0; return NULL; }
        if (!make_view(t->img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &t->view)) return NULL;
        t->set_n = make_descriptor(t->view, s_smp_n, s_dpool_fix);
        t->set_l = make_descriptor(t->view, s_smp_l, s_dpool_fix);
        if (!target_upload(t)) return NULL;   /* seed from guest VRAM */
    } else if (!t->gpu_valid) {
        if (!target_upload(t)) return NULL;   /* CPU dirtied VRAM (movie/DMA): re-seed */
    }

    DepthEnt *d = depth_acquire(zba, zstride);
    if (!d) return NULL;
    if (t->dep != d || !t->fb) {
        if (t->fb) vkDestroyFramebuffer(s_dev, t->fb, NULL);
        VkImageView views[2] = { t->view, d->view };
        VkFramebufferCreateInfo fbc = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fbc.renderPass = s_rp; fbc.attachmentCount = 2; fbc.pAttachments = views;
        fbc.width = SW; fbc.height = SH; fbc.layers = 1;
        if (vkCreateFramebuffer(s_dev, &fbc, NULL, &t->fb) != VK_SUCCESS) return NULL;
        t->dep = d;
    }
    t->lru = s_lru++;
    return t;
}

/* Ensure s_cur points at the GE's current target, submitting pending work on a switch. */
static int begin_target(void) {
    uint32_t fba = s_ge->fbp & 0x001FFFFFu;
    uint32_t stride = s_ge->fbw ? s_ge->fbw : 512;
    if (stride > 512) stride = 512;
    if (s_cur && s_cur->used && s_cur->fba == fba &&
        s_cur->fmt == (s_ge->fbfmt & 3) && s_cur->stride == stride && s_cur->gpu_valid) {
        s_cur->lru = s_lru++;
        return 1;
    }
    if (s_nbatch) submit_pending();
    s_cur = target_acquire();
    return s_cur != NULL;
}

/* ---- texture cache (RAM textures, decoded by ge.c's reference sampler) ------------------- */

static uint64_t fnv64(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* The same job, 8 bytes at a time, for the hashes that only live in memory (fnv64 also names texture
 * pack files). Every textured state change hashes the palette and samples of the texture: ~3 KB. */
static uint64_t mix64(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t w; memcpy(&w, p, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 32;
    }
    return n ? fnv64(h, p, n) : h;
}

static uint64_t tex_hash(void) {
    uint32_t bpp_num;
    switch (s_ge->tex_fmt) {
        case 3: case 7: bpp_num = 32; break;
        case 4: bpp_num = 4;  break;
        case 5: bpp_num = 8;  break;
        default: bpp_num = 16; break;
    }
    uint32_t stride = s_ge->tex_bufw ? s_ge->tex_bufw : (uint32_t)s_ge->tex_w;
    uint64_t bytes = ((uint64_t)stride * (uint64_t)s_ge->tex_h * bpp_num) >> 3;
    if (bytes > 4u << 20) bytes = 4u << 20;
    const uint8_t *p = (const uint8_t *)SR_HOST(s_ge->tex_addr);
    uint64_t h = 1469598103934665603ull;
    h = mix64(h, &bytes, sizeof(bytes));
    /* VRAM textures are often drawn into by the CPU a little at a time (the boot "saves data
     * automatically" notice is text written into a mostly black 512x512 image): sparse samples
     * miss that and the stale first upload shows (black). Hash all of it, 8 bytes at a time. */
    if ((s_ge->tex_addr & 0x0F000000u) == 0x04000000u) {
        const uint64_t *w = (const uint64_t *)p;
        for (uint64_t i = 0; i < bytes / 8; i++) h = (h ^ w[i]) * 0x100000001b3ull + (h >> 29);
        return h;
    }
    uint64_t step = bytes / 64; if (step < 16) step = 16;
    for (uint64_t off = 0; off + 16 <= bytes; off += step) h = mix64(h, p + off, 16);
    if (bytes >= 16) h = mix64(h, p + bytes - 16, 16);
    return h;
}

/* Palette identity for CLUT textures. This must be part of the cache KEY, not just the
 * content hash: particle systems (explosions, fire) draw one greyscale texture through
 * many palettes in a single frame. Keyed without the CLUT those draws alias one cache
 * entry and ping-pong it — a full CPU decode + GPU upload + queue wait on EVERY draw. */
static uint64_t clut_hash(void) {
    static uint64_t h; static uint32_t gen, fmt; static int have = 0;
    if (have && gen == s_ge->clut_gen && fmt == s_ge->clut_fmt) return h;   /* no palette load since */
    h = 1469598103934665603ull;
    h = mix64(h, s_ge->clutram, sizeof(s_ge->clutram));
    h = mix64(h, &s_ge->clut_fmt, sizeof(s_ge->clut_fmt));
    gen = s_ge->clut_gen; fmt = s_ge->clut_fmt; have = 1;
    return h;
}

/* Decode the current CLUT into a palette row for a depal draw and return the row. The row
 * is reused while the palette is unchanged; a wrap of the ring first renders the pending
 * batches, which may still reference the rows being overwritten. */
static int clut_row_get(void) {
    uint64_t h = clut_hash();
    if (s_clut_row >= 0 && h == s_clut_row_hash) return s_clut_row;
    int row = s_clut_row + 1;
    if (row >= CLUT_ROWS) { submit_pending(); row = 0; }
    const uint32_t uo = up_alloc(CLUT_W * 4);
    uint32_t *px = (uint32_t *)(s_up_map + uo);
    const uint32_t epsm = s_ge->clut_fmt & 3;
    for (uint32_t i = 0; i < CLUT_W; i++) {
        uint32_t raw;
        if (epsm == 3) memcpy(&raw, &s_ge->clutram[(i * 4) & 2047], 4);
        else { uint16_t r16; memcpy(&r16, &s_ge->clutram[(i * 2) & 2047], 2); raw = r16; }
        px[i] = fb_unpack(raw, epsm);
    }
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, s_clutimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_clut_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bic = {0};
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.bufferOffset = uo;
    bic.imageOffset.y = row;
    bic.imageExtent.width = CLUT_W; bic.imageExtent.height = 1; bic.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_cmd, s_up, s_clutimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    to_layout(s_cmd, s_clutimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_clut_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    cmd_submit();
    s_clut_row = row;
    s_clut_row_hash = h;
    return row;
}

/* ---- texture packs ------------------------------------------------------------------------
 * textures/<hash>.png (next to the executable) replaces a game texture; the image may be any
 * size (higher resolution for HD packs): it is sampled with the game's own UVs. <hash> is 16 hex
 * digits of a hash of the texture as decoded (its RGBA pixels and size), so it does not depend
 * on where the game keeps it. graphics.cfg texture_dump=1 (or SR_TEXDUMP=1) writes every texture
 * the game uses to textures/dump/<hash>.png: edit a copy, put it in textures/, restart. */
static int       s_tp_init = 0, s_tp_dump = 0, s_tp_n = 0;
static uint64_t *s_tp_have = NULL;          /* sorted hashes of textures/*.png */
static uint64_t  s_tp_dumped[8192]; static int s_tp_ndumped = 0;
static char s_tp_dir[MAX_PATH];             /* <SR_MODDIR or .>/textures */
static int u64cmp(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
/* PPSSPP texture packs (textures.ini in textures/ or textures/ULUS10567/), texpack_ppsspp.c */
int ppx_init(const char *texdir);
const char *ppx_lookup(const GeState *ge);
static int s_ppx_n = 0;
static void tp_init(void) {
    s_tp_init = 1;
    const char *e = getenv("SR_TEXDUMP");
    s_tp_dump = e ? atoi(e) != 0 : sdl3vk_cfg_get("texture_dump", 0) != 0;
    const char *md = getenv("SR_MODDIR");   /* test runs keep the player's folder clean */
    snprintf(s_tp_dir, sizeof(s_tp_dir), "%s/textures", md && *md ? md : ".");
    char pat[MAX_PATH + 16];
    if (s_tp_dump) {
        CreateDirectoryA(s_tp_dir, NULL);
        snprintf(pat, sizeof(pat), "%s/dump", s_tp_dir); CreateDirectoryA(pat, NULL);
    }
    if (!sdl3vk_cfg_get("texture_packs", 1)) return;   /* launcher / graphics.cfg: packs off */
    s_ppx_n = ppx_init(s_tp_dir);
    WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof(pat), "%s/*.png", s_tp_dir);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    int cap = 0;
    do {
        unsigned long long v; char tail[8];
        if (sscanf(fd.cFileName, "%16llx%7s", &v, tail) != 2 || _stricmp(tail, ".png")) continue;
        if (s_tp_n == cap) { cap = cap ? cap * 2 : 256; s_tp_have = realloc(s_tp_have, (size_t)cap * sizeof(uint64_t)); }
        s_tp_have[s_tp_n++] = v;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(s_tp_have, (size_t)s_tp_n, sizeof(uint64_t), u64cmp);
    fprintf(stderr, "texture pack: %d replacement textures in textures/\n", s_tp_n);
}
/* The replacement for the texture just decoded into px (w x h), or NULL. Dumps it if asked. */
static uint32_t *tp_replace(const uint32_t *px, int w, int h, int *rw, int *rh) {
    if (!s_tp_init) tp_init();
    if (s_ppx_n) {                                      /* a PPSSPP pack: its key first */
        const char *pp = ppx_lookup(s_ge);
        if (pp) { uint32_t *img = sdl3vk_png_load(pp, rw, rh); if (img) return img; }
    }
    if (!s_tp_n && !s_tp_dump) return NULL;
    uint64_t th = 1469598103934665603ull;
    th = fnv64(th, &w, sizeof(w)); th = fnv64(th, &h, sizeof(h));
    th = fnv64(th, px, (size_t)w * (size_t)h * 4);
    char path[MAX_PATH + 40];
    if (s_tp_dump) {
        int seen = 0;
        for (int i = 0; i < s_tp_ndumped; i++) if (s_tp_dumped[i] == th) { seen = 1; break; }
        if (!seen && s_tp_ndumped < 8192) {
            s_tp_dumped[s_tp_ndumped++] = th;
            snprintf(path, sizeof(path), "%s/dump/%016llx.png", s_tp_dir, (unsigned long long)th);
            if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) sdl3vk_png_save(path, px, w, h);
        }
    }
    if (!s_tp_n || !bsearch(&th, s_tp_have, (size_t)s_tp_n, sizeof(uint64_t), u64cmp)) return NULL;
    snprintf(path, sizeof(path), "%s/%016llx.png", s_tp_dir, (unsigned long long)th);
    return sdl3vk_png_load(path, rw, rh);
}

static void tex_free(TexEnt *e) {
    vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &e->set);
    vkDestroySampler(s_dev, e->smp, NULL);
    vkDestroyImageView(s_dev, e->view, NULL);
    vkDestroyImage(s_dev, e->img, NULL);
    vkFreeMemory(s_dev, e->mem, NULL);
}

static uint64_t s_texlru = 1;

/* Evict the least-recently-used quarter of the cache (the working set survives; the
 * old full-clear rebuilt EVERY texture every frame once a scene exceeded the cap). */
static void tex_evict_lru(void) {
    fi_invalidate();                       /* logged batches may reference freed sets */
    vkDeviceWaitIdle(s_dev);
    int goal = s_tex_n - MAX_TEX / 4;
    while (s_tex_n > goal) {
        int v = 0;
        for (int i = 1; i < s_tex_n; i++)
            if (s_tex[i].lru < s_tex[v].lru) v = i;
        TexEnt *e = &s_tex[v];
        tex_free(e);
        *e = s_tex[--s_tex_n];
    }
}

/* In bands that fit the staging ring: a texture pack's 4096x4096 image is 64 MB, the ring 32. */
static int tex_upload(VkImage img, const uint32_t *px, int w, int h) {
    const size_t row = (size_t)w * 4;
    const int band = (int)(UP_SIZE / row);
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    for (int y = 0; y < h; y += band) {
        const int n = h - y < band ? h - y : band;
        const uint32_t uo = up_alloc((uint32_t)(row * (size_t)n));
        memcpy(s_up_map + uo, px + (size_t)y * (size_t)w, row * (size_t)n);
        if (!cmd_begin()) return 0;
        to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, &lay, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy bic = {0};
        bic.bufferOffset = uo;
        bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bic.imageSubresource.layerCount = 1;
        bic.imageOffset.y = y;
        bic.imageExtent.width = (uint32_t)w; bic.imageExtent.height = (uint32_t)n; bic.imageExtent.depth = 1;
        vkCmdCopyBufferToImage(s_cmd, s_up, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        if (y + n >= h) to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, &lay, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!cmd_submit()) return 0;
    }
    return 1;
}

static int tex_make(const uint32_t *px, int w, int h, int linear, int clamp_u, int clamp_v,
                    VkImage *img, VkDeviceMemory *mem, VkImageView *view, VkSampler *smp) {
    if (!make_image((uint32_t)w, (uint32_t)h, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, img, mem))
        return 0;
    if (!tex_upload(*img, px, w, h)) return 0;
    if (!make_view(*img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, view)) return 0;
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.minFilter = sci.magFilter;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = clamp_u ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeV = clamp_v ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    VKC(vkCreateSampler(s_dev, &sci, NULL, smp));
    return 1;
}

/* A texture decoded from VRAM (the slow path) may reach past the target it starts in, or start
 * in plain VRAM and run into one: the Overdive Kill effect reads 256x256 8888 at 0x156000, which
 * starts inside the 128-wide 4444 target at 0x154000 and covers 256 KB behind it. Every live
 * target under those bytes is written back first; before, only the first one was, and the rest
 * of the texture showed stale VRAM (issue #11: noise at the screen edge during Overdive). */
static void readback_under_texture(const GeState *g, const Target *done) {
    static const uint8_t bpp2[11] = { 4, 4, 4, 8, 1, 2, 4, 8, 2, 2, 2 };   /* half-bytes per texel */
    const uint32_t ta = g->tex_addr & 0x001FFFFFu;
    const uint32_t bw = g->tex_bufw ? g->tex_bufw : (uint32_t)g->tex_w;
    const uint32_t len = bw * (uint32_t)g->tex_h * bpp2[g->tex_fmt < 11 ? g->tex_fmt : 3] / 2u;
    for (int i = 0; i < MAX_TGT; i++) {
        Target *ti = &s_tgts[i];
        if (ti == done || !tgt_live(ti)) continue;
        if (ti->fba < ta + len && ta < ti->fba + tgt_len(ti)) target_readback(ti);
    }
}

/* Texture filtering (issue #13; Esc menu, graphics.cfg tex_filter / ui_filter): 0 = as the game
 * asks, 1 = sharp (nearest), 2 = smooth (bilinear). "ui" are 2D screen-space draws (through-mode
 * vertices: HUD, menus, text), the rest is the 3D world. Only textures from main memory follow
 * the setting; framebuffer effects (glow, Overdive) keep the game's own filtering. */
static int s_filt[2] = { -1, -1 };
void gegpu_set_filter(int ui, int v) { s_filt[ui ? 1 : 0] = v; }
static int tex_linear(const GeState *g) {
    const int game = (g->tex_filter & 1) || ((g->tex_filter >> 8) & 1);
    if ((g->tex_addr & 0x0F000000u) == 0x04000000u) return game;      /* VRAM: maybe a render target */
    if (s_filt[0] < 0) { s_filt[0] = sdl3vk_cfg_get("tex_filter", 0); s_filt[1] = sdl3vk_cfg_get("ui_filter", 0); }
    const int o = s_filt[(g->vtype >> 23) & 1];
    return o == 1 ? 0 : o == 2 ? 1 : game;
}

/* Texture upscaling (Esc menu, graphics.cfg tex_upscale = 1 off, 2..4 = xBRZ factor), like
 * PPSSPP's: each texture from main memory is scaled once when it is decoded and kept in the cache.
 * Textures in VRAM (framebuffer effects) and texture-pack replacements are left as they are. */
static int s_upscale = -1;
void gegpu_set_upscale(int f) { s_upscale = f; }
extern void xbrz_scale_rgba(int factor, const uint32_t *src, uint32_t *dst, int w, int h);
static uint32_t *tex_upscale(const uint32_t *px, int w, int h, int *rw, int *rh) {
    if (s_upscale < 0) s_upscale = sdl3vk_cfg_get("tex_upscale", 1);
    const int f = s_upscale;
    if (f < 2 || f > 4 || (s_ge->tex_addr & 0x0F000000u) == 0x04000000u) return NULL;
    uint32_t *out = (uint32_t *)malloc((size_t)w * h * f * f * 4);
    if (!out) return NULL;
    const uint64_t t0 = now_us();
    xbrz_scale_rgba(f, px, out, w, h);
    s_t_texdec += now_us() - t0;
    *rw = w * f; *rh = h * f;
    return out;
}

/* Button prompts (Esc menu, graphics.cfg button_prompts=1): the PSP buttons in the game's font
 * texture (square, triangle, circle, cross, L, R, SELECT, START) are drawn over with Xbox-style
 * ones (X, Y, B, A, LT, RT, VIEW, MENU) from prompts_xbox.h, which tools/gen_xbox_prompts.py draws
 * from scratch. The font is found by the hash of its decoded pixels (as in textures/dump/). */
#include "prompts_xbox.h"
#define FONT_TEX_HASH 0x63ae467143862b79ull
static int s_prompts = -1;
void gegpu_set_prompts(int v) { s_prompts = v; }
static void prompts_patch(uint32_t *px, int w) {
    for (unsigned i = 0; i < sizeof(s_xbox_patch) / sizeof(s_xbox_patch[0]); i++) {
        const XboxPatch *p = &s_xbox_patch[i];
        for (int y = 0; y < p->h; y++)
            memcpy(px + (size_t)(p->y + y) * (size_t)w + p->x, p->px + y * p->w, (size_t)p->w * 4);
    }
}

/* Sharp text (graphics.cfg sharp_text): the game's font is 12 pixels high, so at a higher render
 * scale the linear filter makes wide grey edges out of its grey steps. The font texture, in both
 * its forms (plain, and white letters with a soft black outline), is drawn up to the render scale
 * once when it is decoded: a bicubic curve through the letters' coverage, then a narrower edge.
 * Nothing else is touched; the font is found by its hash like the prompts above. On unless
 * switched off in the Esc menu. */
#define FONT_OUTLINE_HASH 0x3bb06af61c50637bull
#define FONT_EDGE 2.5f                     /* how much narrower the edge gets */
static int s_sharptext = -1;
void gegpu_set_sharp_text(int v) { s_sharptext = v; }
static uint32_t *font_sharpen(const uint32_t *px, int w, int h, uint64_t th, int *rw, int *rh) {
    const int f = sdl3vk_render_scale() > 4 ? 4 : sdl3vk_render_scale();
    if (s_sharptext != 1 || f < 2 || (th != FONT_TEX_HASH && th != FONT_OUTLINE_HASH)) return NULL;
    const int W = w * f, H = h * f, outline = th == FONT_OUTLINE_HASH;
    uint32_t *out = (uint32_t *)malloc((size_t)W * H * 4);
    float *row = (float *)malloc((size_t)W * h * 2 * sizeof(float));   /* scaled across: letter, alpha */
    if (!out || !row) { free(out); free(row); return NULL; }
    float k[4][4]; int o[4];                            /* Catmull-Rom weights per sub-pixel */
    for (int i = 0; i < f; i++) {
        float t = ((float)i + 0.5f) / (float)f - 0.5f;
        o[i] = t < 0.0f ? -2 : -1; if (t < 0.0f) t += 1.0f;
        k[i][0] = ((-0.5f * t + 1.0f) * t - 0.5f) * t;  k[i][1] = (1.5f * t - 2.5f) * t * t + 1.0f;
        k[i][2] = ((-1.5f * t + 2.0f) * t + 0.5f) * t;  k[i][3] = (0.5f * t - 0.5f) * t * t;
    }
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        float c[5], a[5];                               /* the texels x-2 .. x+2 */
        for (int n = 0; n < 5; n++) {
            const int sx = x + n - 2 < 0 ? 0 : x + n - 2 >= w ? w - 1 : x + n - 2;
            const uint32_t p = px[y * w + sx];
            a[n] = (float)(p >> 24); c[n] = outline ? (float)(p & 0xFF) : a[n];
        }
        float *d = row + ((size_t)y * W + (size_t)x * f) * 2;
        for (int i = 0; i < f; i++, d += 2) {
            const float *q = k[i], *ci = c + o[i] + 2, *ai = a + o[i] + 2;
            d[0] = q[0] * ci[0] + q[1] * ci[1] + q[2] * ci[2] + q[3] * ci[3];
            d[1] = q[0] * ai[0] + q[1] * ai[1] + q[2] * ai[2] + q[3] * ai[3];
        }
    }
    for (int y = 0; y < H; y++) {
        const float *r[4], *q = k[y % f];
        for (int n = 0; n < 4; n++) { int sy = y / f + o[y % f] + n; sy = sy < 0 ? 0 : sy >= h ? h - 1 : sy; r[n] = row + (size_t)sy * W * 2; }
        uint32_t *d = out + (size_t)y * W;
        for (int x = 0; x < W; x++) {
            float c = q[0] * r[0][x * 2] + q[1] * r[1][x * 2] + q[2] * r[2][x * 2] + q[3] * r[3][x * 2];
            c = (c - 127.5f) * FONT_EDGE + 127.5f;
            c = c < 0.0f ? 0.0f : c > 255.0f ? 255.0f : c;
            const uint32_t ci = (uint32_t)(int)(c + 0.5f);
            if (!outline) { d[x] = ci << 24 | 0xFFFFFFu; continue; }
            float a = q[0] * r[0][x * 2 + 1] + q[1] * r[1][x * 2 + 1] + q[2] * r[2][x * 2 + 1] + q[3] * r[3][x * 2 + 1];
            a = a < 0.0f ? 0.0f : a > 255.0f ? 255.0f : a;
            d[x] = (uint32_t)(int)(a + 0.5f) << 24 | ci << 16 | ci << 8 | ci;
        }
    }
    free(row);
    *rw = W; *rh = H;
    return out;
}
/* The font as it goes to the GPU: the chosen prompts (in place), then sharp text (or NULL). */
static uint32_t *font_prepare(uint32_t *px, int w, int h, int *rw, int *rh) {
    if (w != 512 || h != 256 || (s_prompts != 1 && s_sharptext != 1)) return NULL;
    uint64_t th = 1469598103934665603ull;
    th = fnv64(th, &w, sizeof(w)); th = fnv64(th, &h, sizeof(h));
    th = fnv64(th, px, (size_t)w * (size_t)h * 4);
    if (s_prompts == 1 && th == FONT_TEX_HASH) prompts_patch(px, w);
    return font_sharpen(px, w, h, th, rw, rh);
}

static VkDescriptorSet tex_get(void) {
    int w = s_ge->tex_w, h = s_ge->tex_h;
    if (w <= 0 || h <= 0 || w > 512 || h > 512) return s_white_set;
    int linear  = tex_linear(s_ge);
    int clamp_u = s_ge->tex_wrap & 1, clamp_v = (s_ge->tex_wrap >> 8) & 1;
    uint64_t key = (uint64_t)s_ge->tex_addr | ((uint64_t)s_ge->tex_fmt << 32)
                 | ((uint64_t)(uint32_t)w << 36) | ((uint64_t)(uint32_t)h << 46)
                 | ((uint64_t)s_ge->tex_swizzle << 56) | ((uint64_t)(unsigned)linear << 57)
                 | ((uint64_t)(unsigned)clamp_u << 58) | ((uint64_t)(unsigned)clamp_v << 59);
    key ^= (uint64_t)s_ge->tex_bufw << 16;
    if (s_upscale < 0) s_upscale = sdl3vk_cfg_get("tex_upscale", 1);
    key ^= (uint64_t)(s_upscale > 1 ? s_upscale : 0) << 60;   /* a new factor makes new entries */
    if (s_prompts < 0) s_prompts = sdl3vk_cfg_get("button_prompts", 0) != 0;
    if (s_sharptext < 0) s_sharptext = sdl3vk_cfg_get("sharp_text", 1) != 0;
    if (s_sharptext && w == 512 && h == 256) key ^= 0x5bd1e9955bd1e995ull;
    key ^= (uint64_t)s_prompts << 63;                          /* and so do other prompts */
    if (s_ge->tex_fmt >= 4 && s_ge->tex_fmt <= 7)
        key ^= clut_hash() | 1;        /* distinct entry per (texture, palette) pair */
    uint64_t hash = tex_hash();
    for (int i = 0; i < s_tex_n; i++) {
        TexEnt *e = &s_tex[i];
        if (e->key != key) continue;
        e->lru = s_texlru++;
        if (e->hash == hash) { e->pending = 1; return e->set; }
        /* same texture state, new contents: update in place (cache stays bounded) */
        if (e->pending) submit_pending();
        { const uint64_t t0 = now_us(); ge_decode_tex_rgba(s_texscratch); s_t_texdec += now_us() - t0; }
        int rw = w, rh = h;
        uint32_t *rep = tp_replace(s_texscratch, w, h, &rw, &rh);
        if (!rep && !(rep = font_prepare(s_texscratch, w, h, &rw, &rh))) rep = tex_upscale(s_texscratch, w, h, &rw, &rh);
        if (rep && rw == e->w && rh == e->h) {  /* same size as before: just new pixels */
            const int ok = tex_upload(e->img, rep, rw, rh);
            free(rep);
            if (!ok) return s_white_set;
        } else if (rep || e->w != w || e->h != h) {   /* a replacement (or back from one): new image size */
            vkDeviceWaitIdle(s_dev);
            fi_invalidate();
            tex_free(e);
            const int ok = tex_make(rep ? rep : s_texscratch, rep ? rw : w, rep ? rh : h, linear, clamp_u, clamp_v,
                                    &e->img, &e->mem, &e->view, &e->smp);
            const int has = rep != NULL;
            free(rep);
            e->set = ok ? make_descriptor(e->view, e->smp, s_dpool_tex) : VK_NULL_HANDLE;
            if (!e->set) { *e = s_tex[--s_tex_n]; return s_white_set; }
            e->w = has ? rw : w; e->h = has ? rh : h;
        } else if (!tex_upload(e->img, s_texscratch, e->w, e->h)) return s_white_set;
        e->hash = hash;
        e->pending = 1;
        s_cnt_texup++;
        return e->set;
    }

    if (s_tex_n >= MAX_TEX) {
        submit_pending();   /* batches reference sets about to be freed */
        tex_evict_lru();
    }
    { const uint64_t t0 = now_us(); ge_decode_tex_rgba(s_texscratch); s_t_texdec += now_us() - t0; }
    TexEnt *e = &s_tex[s_tex_n];
    memset(e, 0, sizeof(*e));
    int rw = w, rh = h;
    uint32_t *rep = tp_replace(s_texscratch, w, h, &rw, &rh);
    if (!rep && !(rep = font_prepare(s_texscratch, w, h, &rw, &rh))) rep = tex_upscale(s_texscratch, w, h, &rw, &rh);
    const int ok = tex_make(rep ? rep : s_texscratch, rep ? rw : w, rep ? rh : h, linear, clamp_u, clamp_v,
                            &e->img, &e->mem, &e->view, &e->smp);
    const int has = rep != NULL;
    free(rep);
    if (!ok) return s_white_set;
    e->set = make_descriptor(e->view, e->smp, s_dpool_tex);
    if (!e->set) return s_white_set;
    e->key = key; e->hash = hash;
    e->w = has ? rw : w; e->h = has ? rh : h;
    e->pending = 1;
    e->lru = s_texlru++;
    s_cnt_texup++;
    s_tex_n++;
    return e->set;
}

/* ---- capture --------------------------------------------------------------------------- */

static float snap16(float v) { return floorf(v * 16.0f + 0.375f) * (1.0f / 16.0f); }

static const GeVtx *s_put_prev = NULL;   /* next put_vert's previous-frame position, if any */
static void put_vert(float x, float y, float z, float rw, float u, float v, float fog,
                     int r, int g, int b, int a) {
    s_vy[s_nverts] = snap16(y);
    GpuVert *o = &s_vmap[s_nverts++];
    if (s_put_prev && s_put_prev->pcw != 0.0f) {
        o->px = s_put_prev->pcx; o->py = s_put_prev->pcy; o->pz = s_put_prev->pcz; o->pw = s_put_prev->pcw;
    } else o->px = o->py = o->pz = o->pw = 0.0f;
    s_put_prev = NULL;
    o->x = snap16(x); o->y = s_vy[s_nverts - 1]; o->z = z; o->rw = rw;
    o->u = u; o->v = v; o->fog = fog;
    uint32_t cr = (uint32_t)(r < 0 ? 0 : r > 255 ? 255 : r);
    uint32_t cg = (uint32_t)(g < 0 ? 0 : g > 255 ? 255 : g);
    uint32_t cb = (uint32_t)(b < 0 ? 0 : b > 255 ? 255 : b);
    uint32_t ca = (uint32_t)(a < 0 ? 0 : a > 255 ? 255 : a);
    o->rgba = cr | (cg << 8) | (cb << 16) | (ca << 24);
}

/* PSP blend factor -> VkBlendFactor + shader premultiply flags. Never fails: factors
 * with no VK equivalent are approximated (see file header). */
static int map_factor(uint32_t f, int src_side, uint32_t fixed, int *need_const, int *premul) {
    switch (f & 0xF) {
        case 0: return src_side ? VK_BLEND_FACTOR_DST_COLOR : VK_BLEND_FACTOR_SRC_COLOR;
        case 1: return src_side ? VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 2: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 3: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 4: return VK_BLEND_FACTOR_DST_ALPHA;
        case 5: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 6: { /* 2*src alpha: exact on the src side (shader premultiplies rgb) */
            if (src_side) { *premul = F_SA2X; return VK_BLEND_FACTOR_ONE; }
            /* dst side: the shader's second output carries min(1, 2*alpha) (dual-source
             * blending); without the feature, halved (the vortex in the finale washed out) */
            extern int sdl3vk_dual_src;
            return sdl3vk_dual_src ? VK_BLEND_FACTOR_SRC1_ALPHA : VK_BLEND_FACTOR_SRC_ALPHA;
        }
        case 7: {
            if (src_side) { *premul = F_SA2XI; return VK_BLEND_FACTOR_ONE; }
            extern int sdl3vk_dual_src;
            return sdl3vk_dual_src ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        }
        case 8: return VK_BLEND_FACTOR_DST_ALPHA;              /* 2*dst alpha approx */
        case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        default:
            if ((fixed & 0xFFFFFF) == 0)        return VK_BLEND_FACTOR_ZERO;
            if ((fixed & 0xFFFFFF) == 0xFFFFFF) return VK_BLEND_FACTOR_ONE;
            *need_const = 1;
            return VK_BLEND_FACTOR_CONSTANT_COLOR;
    }
}

/* Build pipeline key + push constants for the current GE state. Always succeeds. */
static void build_state(int persp, int sprite, Batch *b) {
    GeState *g = s_ge;
    PipeKey *k = &b->key;
    memset(b, 0, sizeof(*b));

    int clear = g->clear;
    int premul = 0;

    /* scissor, clamped to the drawable region */
    int sx1 = g->scis_x1 > 0 ? g->scis_x1 : 0, sy1 = g->scis_y1 > 0 ? g->scis_y1 : 0;
    int ws_x2 = DRAW_W - 1;
    if (g->ws_clip) {   /* widescreen: a squeezed flat draw stays inside the PSP screen's area */
        extern float g_ge_ws;
        const int half = (int)(240.0f / g_ge_ws);
        if (sx1 < 240 - half) sx1 = 240 - half;
        ws_x2 = 240 + half - 1;
    }
    int sx2 = g->scis_x2 < ws_x2 ? g->scis_x2 : ws_x2;
    int sy2 = g->scis_y2 < FB_H - 1 ? g->scis_y2 : FB_H - 1;
    if (sx1 > sx2 || sy1 > sy2) { b->sw = 0; return; }   /* nothing drawable */
    b->sx = sx1; b->sy = sy1; b->sw = sx2 - sx1 + 1; b->sh = sy2 - sy1 + 1;

    int stencil_flag = 0;                  /* F_STENCIL: alpha output = stencil value */
    /* color write mask (partial-byte masks approximate: >= 0x80 disables the channel) */
    if (clear) {
        k->cmask = ((g->clear_mode & 0x100) ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                               VK_COLOR_COMPONENT_B_BIT) : 0)
                 | ((g->clear_mode & 0x200) ? VK_COLOR_COMPONENT_A_BIT : 0);
    } else {
        uint32_t mr = g->mask_rgb & 0xFF, mg = (g->mask_rgb >> 8) & 0xFF, mb = (g->mask_rgb >> 16) & 0xFF;
        uint32_t ma = (uint32_t)g->mask_alpha & 0xFF;
        k->cmask = (mr >= 0x80 ? 0 : VK_COLOR_COMPONENT_R_BIT) | (mg >= 0x80 ? 0 : VK_COLOR_COMPONENT_G_BIT)
                 | (mb >= 0x80 ? 0 : VK_COLOR_COMPONENT_B_BIT) | (ma >= 0x80 ? 0 : VK_COLOR_COMPONENT_A_BIT);
        /* Framebuffer alpha is the stencil buffer: outside clear mode only stencil ops change
         * it (PPSSPP's software renderer: new_color |= stencil << 24), never the fragment's
         * alpha or blending. With the stencil test off it stays as it was. SR_ALPHAWRITE=1
         * restores the old behaviour (blended alpha written). */
        static int aw = -1;
        if (aw < 0) aw = getenv("SR_ALPHAWRITE") ? 1 : 0;
        static int am = -1;   /* SR_ALPHAMASK_MODE (bisecting): 0 all targets, 1 display only, 2 others only */
        if (am < 0) { const char *e = getenv("SR_ALPHAMASK_MODE"); am = e ? atoi(e) : 0; }
        const int disp = (g->fbp & 0xFFFFFF) < 0x110000;
        if (!g->stencil_enable && !aw && (am == 0 || (am == 1 && disp) || (am == 2 && !disp)))
            k->cmask &= (uint8_t)~VK_COLOR_COMPONENT_A_BIT;
        /* Stencil test on: the stencil value is the alpha channel. The op for passing pixels
         * decides what is written: REPLACE -> ref, ZERO -> 0 (the shader outputs it as alpha,
         * blending leaves alpha alone), KEEP -> nothing. This game only uses func ALWAYS with
         * REPLACE (ref 0) while drawing 3D. Not emulated: other test functions (there is no
         * stencil buffer to test against), INVERT/INCR/DECR (need the old value: kept as is),
         * and the zfail op (depth-failed pixels keep their alpha). */
        static int nsa = -1;  /* SR_NOSTENCILALPHA=1 (bisecting): stencil test on keeps blended alpha */
        if (nsa < 0) nsa = getenv("SR_NOSTENCILALPHA") ? 1 : 0;
        if (g->stencil_enable && !aw && !nsa) {
            const uint32_t func = g->stencil_test & 7, ref = (g->stencil_test >> 8) & 0xFF;
            const uint32_t zpass = (g->stencil_op >> 16) & 7;
            static int warned = 0;
            if ((func != 1 || zpass > 2) && warned < 8) {
                warned++;
                fprintf(stderr, "GE stencil: func %u ref %02x ops %06x - approximated (alpha kept)\n",
                        func, ref, g->stencil_op & 0xFFFFFF);
            }
            if (zpass == 2 || zpass == 1) {
                stencil_flag = F_STENCIL;
                b->pc.texenv[3] = (float)(zpass == 2 ? ref : 0) / 255.0f;
                k->arepl = 1;
            } else k->cmask &= (uint8_t)~VK_COLOR_COMPONENT_A_BIT;
        }
    }

    /* blending */
    b->bconst[3] = 1.0f;
    if (!clear && g->blend_enable) {
        uint32_t eq = (g->blend_mode >> 8) & 7;
        int nc_a = 0, nc_b = 0;
        int sf = map_factor(g->blend_mode & 0xF, 1, g->blend_fixa, &nc_a, &premul);
        int df = map_factor((g->blend_mode >> 4) & 0xF, 0, g->blend_fixb, &nc_b, &premul);
        if (nc_a && nc_b && (g->blend_fixa & 0xFFFFFF) != (g->blend_fixb & 0xFFFFFF)) {
            /* one constant register in VK: keep src exact, round dst to ZERO/ONE */
            uint32_t fb_ = g->blend_fixb;
            uint32_t lum = (fb_ & 0xFF) + ((fb_ >> 8) & 0xFF) + ((fb_ >> 16) & 0xFF);
            df = lum >= 384 ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
            nc_b = 0;
        }
        {   /* SR_BLENDLOG: report each approximated blend setup once */
            static int bl = -1; static uint32_t seen[64]; static int nseen = 0;
            if (bl < 0) bl = getenv("SR_BLENDLOG") ? 1 : 0;
            const uint32_t fa = g->blend_mode & 0xF, fb = (g->blend_mode >> 4) & 0xF;
            extern int sdl3vk_dual_src;   /* doubled SRC alpha on the dst side is exact with dual-source blending */
            const char *why = eq >= 3 ? "min/max/absdiff equation" : (((fb == 6 || fb == 7) && !sdl3vk_dual_src) || fa == 8 || fa == 9 || fb == 8 || fb == 9)
                              ? "doubled alpha factor" : (fa >= 10 && fb >= 10 && (g->blend_fixa & 0xFFFFFF) != (g->blend_fixb & 0xFFFFFF)
                                 && (g->blend_fixb & 0xFFFFFF) != 0 && (g->blend_fixb & 0xFFFFFF) != 0xFFFFFF) ? "two FIX constants" : NULL;
            const uint32_t key = g->blend_mode ^ (g->blend_fixa * 31) ^ (g->blend_fixb * 131);
            int known = 0;
            for (int i = 0; i < nseen; i++) if (seen[i] == key) known = 1;
            if (bl && why && !known && nseen < 64) {
                seen[nseen++] = key;
                fprintf(stderr, "BLEND approx (%s): mode=%06x fixa=%06x fixb=%06x tex=%d fb=%06x\n", why, g->blend_mode,
                        g->blend_fixa & 0xFFFFFF, g->blend_fixb & 0xFFFFFF, g->tex_enable, g->fbp);
            }
        }
        uint32_t fixed = nc_a ? g->blend_fixa : g->blend_fixb;
        b->bconst[0] = (float)(fixed & 0xFF) / 255.0f;
        b->bconst[1] = (float)((fixed >> 8) & 0xFF) / 255.0f;
        b->bconst[2] = (float)((fixed >> 16) & 0xFF) / 255.0f;
        k->blend_on = 1;
        k->srcf = (uint8_t)sf; k->dstf = (uint8_t)df;
        switch (eq) {
            case 1:  k->eq = VK_BLEND_OP_SUBTRACT; break;
            case 2:  k->eq = VK_BLEND_OP_REVERSE_SUBTRACT; break;
            case 3:  k->eq = VK_BLEND_OP_MIN; break;          /* factors ignored: approx */
            case 4:  k->eq = VK_BLEND_OP_MAX; break;
            case 5:  k->eq = VK_BLEND_OP_SUBTRACT; break;     /* absdiff: approx */
            default: k->eq = VK_BLEND_OP_ADD; break;
        }
    }

    /* depth */
    static const uint8_t zmap[8] = {
        VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_NOT_EQUAL,
        VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL,
    };
    if (clear) {
        /* clear mode (sprites AND triangles): bit 10 = unconditional depth fill, no test */
        k->ztest = k->zwrite = (g->clear_mode & 0x400) ? 1 : 0;
        k->zfunc = VK_COMPARE_OP_ALWAYS;
    } else {
        k->ztest = g->ztest_enable ? 1 : 0;
        k->zwrite = (k->ztest && !g->zwrite_disable) ? 1 : 0;
        k->zfunc = k->ztest ? zmap[g->ztest & 7] : VK_COMPARE_OP_ALWAYS;
    }

    /* culling: draw_prim already reordered vertices; rasterizer keeps positive winding */
    k->cull = (!sprite && g->cull_enable && !clear) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;

    /* fragment config */
    int textured = g->tex_enable && !clear && g->tex_addr;
    if (k->arepl && k->blend_on) {          /* see pipe_create: the shader alpha feeds the blend */
        if (b->pc.texenv[3] == 0.0f) k->arepl = 2;
        else { k->arepl = 0; k->cmask &= (uint8_t)~VK_COLOR_COMPONENT_A_BIT; }   /* nonzero ref: not seen; keep */
        stencil_flag = 0;
    }
    int flags = premul | stencil_flag;
    if (clear) flags |= F_CLEAR;
    if (persp && !(clear && sprite)) flags |= F_PERSP;   /* minz/maxz discard */
    if (persp && g->fog_enable && !clear) flags |= F_FOG;
    b->pc.texsize[0] = b->pc.texsize[1] = 1.0f;
    if (textured) {
        flags |= F_TEX;
        if (g->tex_func & 0x100)   flags |= F_RGBA;
        if (g->tex_func & 0x10000) flags |= F_DBL;
        if (!tex_linear(g)) flags |= F_NEAREST;
        b->pc.texsize[0] = (float)g->tex_w;
        b->pc.texsize[1] = (float)g->tex_h;
    }
    b->pc.cfg[1] = (!clear && g->atest_enable) ? (int32_t)g->atest : 1 /* func ALWAYS */;
    b->pc.cfg[2] = (int32_t)g->minz;
    b->pc.cfg[3] = (int32_t)g->maxz;
    b->pc.texenv[0] = (float)(g->tex_env & 0xFF) / 255.0f;
    b->pc.texenv[1] = (float)((g->tex_env >> 8) & 0xFF) / 255.0f;
    b->pc.texenv[2] = (float)((g->tex_env >> 16) & 0xFF) / 255.0f;
    b->pc.fogcol[0] = (float)(g->fog_color & 0xFF) / 255.0f;
    b->pc.fogcol[1] = (float)((g->fog_color >> 8) & 0xFF) / 255.0f;
    b->pc.fogcol[2] = (float)((g->fog_color >> 16) & 0xFF) / 255.0f;

    /* texture binding: a render target sampled directly (render-to-texture), or the
     * RAM-texture cache, or white for untextured */
    b->dset = s_white_set;
    if (textured) {
        Target *src = NULL;
        if ((g->tex_addr & 0x0F000000u) == 0x04000000u) {
            uint32_t ta = g->tex_addr & 0x001FFFFFu;
            /* A target starting exactly at the texture wins over one whose rows merely run over
             * that address: the Overdive effects read the 8888 target at 0x156000, which lies in
             * the range of the 4444 target at 0x154000; taking that one sent the draw down the
             * slow path to stale VRAM (issue #11: pink scanlines, noise at the screen edge). */
            for (int i = 0; i < MAX_TGT && !src; i++)
                if (tgt_live(&s_tgts[i]) && s_tgts[i].fba == ta) src = &s_tgts[i];
            for (int i = 0; i < MAX_TGT && !src; i++) {
                Target *ti = &s_tgts[i];
                if (tgt_live(ti) && ta >= ti->fba && ta < ti->fba + tgt_len(ti)) src = ti;
            }
        }
        if (src) {
            static int nortt = -1;
            if (nortt < 0) { const char *nv = getenv("SR_GPU_NORTT");
                             nortt = (nv && nv[0] && strcmp(nv, "0") != 0) ? 1 : 0; }
            int linear = (g->tex_filter & 1) || ((g->tex_filter >> 8) & 1);
            uint32_t bpp_s = src->fmt == 3 ? 4 : 2;
            uint32_t toff = (g->tex_addr & 0x001FFFFFu) - src->fba;
            s_cnt_rtt++;
            /* GPU-direct: bind the target image, addressing any pixel-aligned sub-rect
             * through the texel offset in texsize.zw — no readback, no CPU decode.
             * tex_fmt must EQUAL the target's psm: reinterpreting one 16-bit format as
             * another scrambles channels/alpha and must go through VRAM pack/unpack.
             * SR_GPU_NORTT=1 forces the readback path for all draws (debug bisect). */
            /* A target read through a palette of the same texel width ("depal": CLUT32 over
             * an 8888 buffer, CLUT16 over a 16-bit one) also stays on the GPU: the shader
             * rebuilds the raw texel and looks it up in a palette row (clut_row_get). */
            int depal = (g->tex_fmt == 7 && src->fmt == 3) || (g->tex_fmt == 6 && src->fmt != 3);
            /* A depal read may also use a different row width than the target was rendered
             * with (the Overdive effect renders 128 wide and reads the same bytes 64 wide):
             * the shader then maps each texel through its linear VRAM offset (depal[3]). */
            const int remap = depal && g->tex_bufw && g->tex_bufw != src->stride;
            if (!nortt && (g->tex_fmt == src->fmt || depal) && !g->tex_swizzle &&
                (g->tex_bufw == src->stride || g->tex_bufw == 0 || remap) && (toff % bpp_s) == 0) {
                uint32_t pix = toff / bpp_s;
                /* The glow buffer (a 128-wide target the game blurs the frame into) holds about
                 * 128x72 texels at 1x and is stretched over the screen, which makes the glow soft.
                 * At a higher internal resolution it kept the scale's detail, so the glow came
                 * back as a sharp copy of the picture a few pixels off: ghosting (issue #21).
                 * Its reads average a scale x scale block (psp.frag F_LOWRES), as at 1x. */
                {   /* SR_RTTLOG=1: render-target reads (which effect reads what) */
                    static int rl = -1, nr = 0; if (rl < 0) rl = getenv("SR_RTTLOG") ? 1 : 0;
                    if (rl && nr < 400) { nr++;
                        fprintf(stderr, "RTT read: tgt %06x stride %u fmt %u | tex %06x %ux%u fmt %u lin %d depal %d through %d -> fb %06x\n",
                                (unsigned)src->fba, (unsigned)src->stride, (unsigned)src->fmt, (unsigned)(g->tex_addr & 0x1FFFFFu),
                                (unsigned)g->tex_w, (unsigned)g->tex_h, (unsigned)g->tex_fmt, linear, depal, persp, sprite,
                                (unsigned)(s_cur ? s_cur->fba : 0)); } }
                { extern uint32_t g_ge_glow_buf;
                  static int sharp = -1; if (sharp < 0) sharp = getenv("SR_GLOWSHARP") ? 1 : 0;   /* A/B tests */
                  if (s_sc > 1 && !sharp && !remap && linear && g_ge_glow_buf && src->fba == (g_ge_glow_buf & 0x001FFFFFu)) {
                      flags |= F_LOWRES;
                      static int n = 0;
                      if (n++ < 3) fprintf(stderr, "gegpu: glow buffer read softened (%ux%u, scale %d)\n", (unsigned)g->tex_w, (unsigned)g->tex_h, s_sc);
                  } }
                if (depal) {
                    flags |= F_DEPAL;
                    b->pc.depal[0] = (int32_t)(src->fmt | ((g->clut_fmt & 3) << 4) | (linear << 8)
                                               | (src->stride << 12));
                    b->pc.depal[1] = (int32_t)(((g->clut_fmt >> 2) & 0x1F) | (((g->clut_fmt >> 8) & 0xFF) << 8)
                                               | ((((g->clut_fmt >> 16) & 0x1F) << 4) << 16));
                    b->pc.depal[2] = clut_row_get();
                    b->pc.depal[3] = remap ? (int32_t)g->tex_bufw : 0;
                    s_cnt_depal++;
                }
                if (src == s_cur) {
                    /* feedback loop: sample a snapshot copy; reuse the previous snapshot
                     * while nothing new has rendered into the target */
                    if (s_nbatch) submit_pending();
                    if (s_snap_src != src || s_snap_srcgen != src->render_gen) {
                        if (cmd_begin()) {
                            to_layout(s_cmd, src->img, VK_IMAGE_ASPECT_COLOR_BIT, &src->layout,
                                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                            to_layout(s_cmd, s_snapimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_snap_layout,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                            VkImageCopy ic = {0};
                            ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                            ic.srcSubresource.layerCount = 1;
                            ic.dstSubresource = ic.srcSubresource;
                            ic.extent.width = SW; ic.extent.height = SH; ic.extent.depth = 1;
                            vkCmdCopyImage(s_cmd, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           s_snapimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
                            to_layout(s_cmd, s_snapimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_snap_layout,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            to_layout(s_cmd, src->img, VK_IMAGE_ASPECT_COLOR_BIT, &src->layout,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            cmd_submit();
                        }
                        s_snap_src = src;
                        s_snap_srcgen = src->render_gen;
                        s_cnt_snap++;
                        if (s_fi_on && s_fi_ok) {
                            if (s_fi_nops < FI_MAX_OPS) {
                                FiOp *op = &s_fi_ops[s_fi_nops++];
                                op->type = FI_OP_SNAP; op->tgt = (int)(src - s_tgts); op->b0 = op->nb = 0;
                            } else fi_invalidate();
                        }
                    }
                    b->dset = linear ? s_snap_l : s_snap_n;
                } else {
                    if (s_nbatch && src->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                        submit_pending();
                    if (src->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && cmd_begin()) {
                        to_layout(s_cmd, src->img, VK_IMAGE_ASPECT_COLOR_BIT, &src->layout,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        cmd_submit();
                    }
                    b->dset = linear ? src->set_l : src->set_n;
                }
                /* texel coords map 1:1 onto the 512x272 image, shifted by the sub-rect */
                b->pc.texsize[0] = (float)FB_W;
                b->pc.texsize[1] = (float)FB_H;
                b->pc.texsize[2] = (float)(pix % src->stride);
                b->pc.texsize[3] = (float)(pix / src->stride);
            } else {
                /* incompatible stride/format reinterpretation: VRAM + decoder (rare) */
                static int nlog = 0;
                if (nlog < 30) {
                    nlog++;
                    fprintf(stderr, "RTT slow: tex=%06x fmt=%u swz=%u bufw=%u %ux%u | tgt fba=%06x fmt=%u stride=%u cur=%d\n",
                            (unsigned)(g->tex_addr & 0x1FFFFFu), (unsigned)g->tex_fmt, (unsigned)g->tex_swizzle,
                            (unsigned)g->tex_bufw, (unsigned)g->tex_w, (unsigned)g->tex_h,
                            (unsigned)src->fba, (unsigned)src->fmt, (unsigned)src->stride, src == s_cur);
                }
                target_readback(src);
                readback_under_texture(g, src);
                b->dset = tex_get();
            }
        } else {
            if ((g->tex_addr & 0x0F000000u) == 0x04000000u) readback_under_texture(g, NULL);
            b->dset = tex_get();
        }
    }
    b->pc.cfg[0] = (int32_t)((g->tex_func & 7) | ((uint32_t)flags << 8));
}

/* ---- built-state template (state rebuilt per CHANGE, not per primitive) ------------------ */

typedef struct {
    uint32_t clear, clear_mode;
    int blend_enable; uint32_t blend_mode, fixa, fixb;
    uint32_t mask_rgb; int mask_alpha;
    int scis[4];
    int ztest_enable, zwrite_disable; uint32_t ztest, minz, maxz;
    int cull_enable; uint32_t cull;
    int tex_enable; uint32_t tex_addr, tex_bufw, tex_fmt, tex_wrap, tex_func, tex_env, tex_filter;
    int tex_w, tex_h; int tex_swizzle;
    uint32_t clut_fmt, clut_gen;
    int atest_enable; uint32_t atest;
    int fog_enable; uint32_t fog_color;
    int persp, sprite;
    uint32_t flushgen;
} StateSnap;
static StateSnap s_snapst;
static Batch     s_tmpl;
static int       s_tmpl_ok = 0;

static void snap_fill(StateSnap *o, int persp, int sprite) {
    GeState *g = s_ge;
    memset(o, 0, sizeof(*o));
    o->clear = (uint32_t)g->clear; o->clear_mode = g->clear_mode;
    o->blend_enable = g->blend_enable; o->blend_mode = g->blend_mode;
    o->fixa = g->blend_fixa; o->fixb = g->blend_fixb;
    o->mask_rgb = g->mask_rgb; o->mask_alpha = g->mask_alpha;
    o->scis[0] = g->scis_x1; o->scis[1] = g->scis_y1; o->scis[2] = g->scis_x2; o->scis[3] = g->scis_y2;
    o->ztest_enable = g->ztest_enable; o->zwrite_disable = g->zwrite_disable;
    o->ztest = g->ztest; o->minz = g->minz; o->maxz = g->maxz;
    o->cull_enable = g->cull_enable; o->cull = g->cull;
    o->tex_enable = g->tex_enable; o->tex_addr = g->tex_addr; o->tex_bufw = g->tex_bufw;
    o->tex_fmt = g->tex_fmt; o->tex_wrap = g->tex_wrap; o->tex_func = g->tex_func;
    o->tex_env = g->tex_env; o->tex_filter = g->tex_filter;
    o->tex_w = g->tex_w; o->tex_h = g->tex_h; o->tex_swizzle = g->tex_swizzle;
    o->clut_fmt = g->clut_fmt; o->clut_gen = g->clut_gen;
    o->atest_enable = g->atest_enable; o->atest = g->atest;
    o->fog_enable = g->fog_enable; o->fog_color = g->fog_color;
    o->persp = persp; o->sprite = sprite;
    o->flushgen = s_flushgen;
}

static void state_get(int persp, int sprite, Batch *out) {
    StateSnap sn; snap_fill(&sn, persp, sprite);
    if (s_tmpl_ok && !memcmp(&sn, &s_snapst, sizeof(sn))) { *out = s_tmpl; return; }
    begin_target();                       /* build_state may bind sibling targets */
    build_state(persp, sprite, &s_tmpl);
    snap_fill(&s_snapst, persp, sprite);  /* re-fill: build_state may have submitted */
    s_tmpl_ok = 1;
    *out = s_tmpl;
}

static void append(Batch *b, uint32_t first, uint32_t count) {
    if (b->sw <= 0 || count == 0) return;
    b->draw = s_fi_draw;                  /* interpolation needs one draw's matrices per batch */
    if (s_nbatch) {
        Batch *last = &s_batch[s_nbatch - 1];
        if (last->first + last->count == first && last->draw == b->draw &&
            !memcmp(&last->key, &b->key, sizeof(b->key)) &&
            last->sx == b->sx && last->sy == b->sy && last->sw == b->sw && last->sh == b->sh &&
            !memcmp(last->bconst, b->bconst, sizeof(b->bconst)) &&
            !memcmp(&last->pc, &b->pc, sizeof(b->pc)) && last->dset == b->dset) {
            last->count += count;
            return;
        }
    }
    b->first = first; b->count = count;
    s_batch[s_nbatch++] = *b;
}

/* Vertex ring between frames: start again at 0 once it is half full. The GPU may still be reading the
 * last frames' vertices, so writing stops short of them (s_vlimit) instead of waiting here for the GPU
 * to finish everything, which held the game up every few frames. */
static uint32_t s_vlimit = MAX_VERTS;
static struct { uint32_t v0, v1; uint64_t sub; } s_vfr[8]; static int s_vfr_i = 0;   /* the last frames' vertices */
static uint32_t s_vfr_v0 = 0;
static void vring_frame(void) {
    if (s_nverts > s_vfr_v0) {
        if (!sub_done(s_vfr[s_vfr_i].sub)) gpu_idle();     /* eight frames behind: never seen */
        s_vfr[s_vfr_i].v0 = s_vfr_v0; s_vfr[s_vfr_i].v1 = s_nverts; s_vfr[s_vfr_i].sub = s_sub_n;
        s_vfr_i = (s_vfr_i + 1) & 7;
    }
    if (s_nverts > MAX_VERTS / 2) s_nverts = 0;
    s_vfr_v0 = s_nverts;
    s_vlimit = MAX_VERTS;
    for (int i = 0; i < 8; i++)
        if (s_vfr[i].v1 > s_nverts && s_vfr[i].v0 < s_vlimit && !sub_done(s_vfr[i].sub)) s_vlimit = s_vfr[i].v0;
}

static void ensure_room(uint32_t verts) {
    if (s_nbatch >= MAX_BATCH - 1) submit_pending();
    if (s_nverts + verts > s_vlimit && s_vlimit < MAX_VERTS) {   /* reached vertices the GPU may still need */
        submit_pending();
        gpu_idle();
        s_vlimit = MAX_VERTS;
    }
    if (s_nverts + verts > MAX_VERTS) {
        /* vertex ring full: submissions in flight may still read the start of the buffer */
        submit_pending();
        gpu_idle();
        s_nverts = s_vfr_v0 = 0;
        fi_invalidate();                  /* this frame's earlier vertices are overwritten */
    }
}

/* ---- primitive hooks ---------------------------------------------------------------------- */

static int skip_draw(void);
static int hook_tri(const GeVtx *A, const GeVtx *B, const GeVtx *C, int persp) {
    if (!s_ready) return 0;
    if (skip_draw()) return 1;
    static int nocull = -1;
    if (nocull < 0) nocull = getenv("SR_NOCULL") ? 1 : 0;
    Batch b;
    state_get(persp, 0, &b);
    if (nocull) b.key.cull = VK_CULL_MODE_NONE;
    if (!begin_target()) return 1;        /* target alloc failed: drop draw, stay on GPU */
    ensure_room(3);
    uint32_t first = s_nverts;
    /* flat shading: provoking vertex is the LAST one on the PSP; clear triangles always
     * use C's color (raster_tri clear branch) */
    int flat = !s_ge->shade_gouraud || s_ge->clear;
    const GeVtx *ca = flat ? C : A;
    const GeVtx *cb = flat ? C : B;
    const int pv = s_draw_has_prev;        /* skinned draw: vertices carry last frame's position */
    s_put_prev = pv ? A : NULL;
    put_vert(A->x, A->y, A->z, A->rw, A->u, A->v, A->fog, ca->r, ca->g, ca->b, ca->a);
    s_put_prev = pv ? B : NULL;
    put_vert(B->x, B->y, B->z, B->rw, B->u, B->v, B->fog, cb->r, cb->g, cb->b, cb->a);
    s_put_prev = pv ? C : NULL;
    put_vert(C->x, C->y, C->z, C->rw, C->u, C->v, C->fog, C->r, C->g, C->b, C->a);
    append(&b, first, 3);
    s_cnt_tri++;
    return 1;
}

/* SR_GPU_SKIPTEX=<hex vram offset>: drop textured draws sampling that address (bisect a
 * post-effect pass without touching the game). */
static int skip_draw(void) {
    static long skip = -2;
    if (skip == -2) { const char *e = getenv("SR_GPU_SKIPTEX"); skip = e ? strtol(e, NULL, 16) : -1; }
    return skip >= 0 && s_ge->tex_enable && (long)(s_ge->tex_addr & 0x001FFFFFu) == skip;
}

static int hook_sprite(const GeVtx *p0, const GeVtx *p1, int persp) {
    if (!s_ready) return 0;
    if (skip_draw()) return 1;
    Batch b;
    state_get(persp, 1, &b);
    if (!begin_target()) return 1;

    float xa = floorf(fminf(p0->x, p1->x)), xb = floorf(fmaxf(p0->x, p1->x));
    float ya = floorf(fminf(p0->y, p1->y)), yb = floorf(fmaxf(p0->y, p1->y));
    if (xb <= xa || yb <= ya) return 1;

    float u0 = p0->u, v0 = p0->v, u1 = p1->u, v1 = p1->v;
    if (persp) {
        u0 = p0->u / (p0->rw != 0.0f ? p0->rw : 1.0f);
        v0 = p0->v / (p0->rw != 0.0f ? p0->rw : 1.0f);
        u1 = p1->u / (p1->rw != 0.0f ? p1->rw : 1.0f);
        v1 = p1->v / (p1->rw != 0.0f ? p1->rw : 1.0f);
    }
    /* The quad's corners carry the vertex UVs, so each pixel centre interpolates to
     * u0 + (x - xa + 0.5) * du: the same pixel-centre convention as triangles. */
    float ua = u0, ub = u1;
    float va = v0, vb = v1;

    float z = p1->z, fog = p1->fog;
    int r = p1->r, g = p1->g, bb_ = p1->b, a = p1->a;

    ensure_room(6);
    uint32_t first = s_nverts;
    put_vert(xa, ya, z, 1.0f, ua, va, fog, r, g, bb_, a);
    put_vert(xb, ya, z, 1.0f, ub, va, fog, r, g, bb_, a);
    put_vert(xa, yb, z, 1.0f, ua, vb, fog, r, g, bb_, a);
    put_vert(xb, ya, z, 1.0f, ub, va, fog, r, g, bb_, a);
    put_vert(xb, yb, z, 1.0f, ub, vb, fog, r, g, bb_, a);
    put_vert(xa, yb, z, 1.0f, ua, vb, fog, r, g, bb_, a);
    append(&b, first, 6);
    s_cnt_spr++;
    return 1;
}

/* Lines as 1-pixel-wide quads (the software DDA's pixel set, approximately). */
static int hook_line(const GeVtx *A, const GeVtx *B, int persp) {
    if (!s_ready) return 0;
    Batch b;
    state_get(persp, 1, &b);              /* sprite semantics: no culling */
    if (!begin_target()) return 1;

    float dx = B->x - A->x, dy = B->y - A->y;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 1e-6f) { dx = 1.0f; dy = 0.0f; len = 1.0f; }
    float nx = -dy / len * 0.5f, ny = dx / len * 0.5f;   /* half-width perpendicular */
    float ex = dx / len * 0.5f, ey = dy / len * 0.5f;    /* endpoint extension */
    float ax = A->x + 0.5f, ay = A->y + 0.5f;            /* DDA truncates; sample centers */
    float bx = B->x + 0.5f, by = B->y + 0.5f;

    /* flat shading uses B (the provoking vertex) */
    int flat = !s_ge->shade_gouraud;
    const GeVtx *cA = flat ? B : A;

    ensure_room(6);
    uint32_t first = s_nverts;
    put_vert(ax - ex - nx, ay - ey - ny, A->z, A->rw, A->u, A->v, A->fog, cA->r, cA->g, cA->b, cA->a);
    put_vert(ax - ex + nx, ay - ey + ny, A->z, A->rw, A->u, A->v, A->fog, cA->r, cA->g, cA->b, cA->a);
    put_vert(bx + ex - nx, by + ey - ny, B->z, B->rw, B->u, B->v, B->fog, B->r, B->g, B->b, B->a);
    put_vert(ax - ex + nx, ay - ey + ny, A->z, A->rw, A->u, A->v, A->fog, cA->r, cA->g, cA->b, cA->a);
    put_vert(bx + ex + nx, by + ey + ny, B->z, B->rw, B->u, B->v, B->fog, B->r, B->g, B->b, B->a);
    put_vert(bx + ex - nx, by + ey - ny, B->z, B->rw, B->u, B->v, B->fog, B->r, B->g, B->b, B->a);
    append(&b, first, 6);
    s_cnt_line++;
    return 1;
}

static int hook_point(const GeVtx *A, int persp) {
    if (!s_ready) return 0;
    Batch b;
    state_get(persp, 1, &b);
    if (!begin_target()) return 1;
    float x0 = floorf(A->x), y0 = floorf(A->y);
    ensure_room(6);
    uint32_t first = s_nverts;
    put_vert(x0,        y0,        A->z, A->rw, A->u, A->v, A->fog, A->r, A->g, A->b, A->a);
    put_vert(x0 + 1.0f, y0,        A->z, A->rw, A->u, A->v, A->fog, A->r, A->g, A->b, A->a);
    put_vert(x0,        y0 + 1.0f, A->z, A->rw, A->u, A->v, A->fog, A->r, A->g, A->b, A->a);
    put_vert(x0 + 1.0f, y0,        A->z, A->rw, A->u, A->v, A->fog, A->r, A->g, A->b, A->a);
    put_vert(x0 + 1.0f, y0 + 1.0f, A->z, A->rw, A->u, A->v, A->fog, A->r, A->g, A->b, A->a);
    put_vert(x0,        y0 + 1.0f, A->z, A->rw, A->u, A->v, A->fog, A->r, A->g, A->b, A->a);
    append(&b, first, 6);
    s_cnt_line++;
    return 1;
}

/* ---- CPU writes to VRAM (movie decode, DMA): invalidate overlapping targets --------------- */

static void hook_vram_dirty(uint32_t addr, uint32_t bytes) {
    if (!s_ready) return;
    if ((addr & 0x0F000000u) != 0x04000000u) return;
    uint32_t a0 = addr & 0x001FFFFFu;
    for (int i = 0; i < MAX_TGT; i++) {
        Target *t = &s_tgts[i];
        if (!t->used || !t->gpu_valid) continue;
        uint32_t bpp_t = t->fmt == 3 ? 4 : 2;
        uint32_t flen = t->stride * FB_H * bpp_t;
        if (a0 < t->fba + flen && t->fba < a0 + bytes) {
            if (t == s_cur && s_nbatch) submit_pending();
            t->gpu_valid = 0;             /* next use re-seeds from guest VRAM */
            s_cnt_dirty++;
        }
    }
}

/* CPU reads of VRAM (DMA memcpy source): materialize overlapping GPU-resident targets first. */
static void hook_vram_read(uint32_t addr, uint32_t bytes) {
    if (!s_ready) return;
    if ((addr & 0x0F000000u) != 0x04000000u) return;
    uint32_t a0 = addr & 0x001FFFFFu;
    int pending = 1;
    for (int i = 0; i < MAX_TGT; i++) {
        Target *t = &s_tgts[i];
        if (!tgt_live(t)) continue;
        if (a0 < t->fba + tgt_len(t) && t->fba < a0 + bytes) {
            if (pending) { submit_pending(); pending = 0; }
            target_readback(t);
        }
    }
}

/* ---- GE block transfer: GPU-side image blit ------------------------------------------------ */

/* Find the target whose address range contains VRAM offset `a` (gpu_valid not required). */
static Target *target_containing(uint32_t a) {
    for (int i = 0; i < MAX_TGT; i++) {
        Target *t = &s_tgts[i];
        if (!t->used || t->superseded) continue;
        uint32_t bpp_t = t->fmt == 3 ? 4 : 2;
        if (a >= t->fba && a < t->fba + t->stride * FB_H * bpp_t) return t;
    }
    return NULL;
}

/* Perform the block transfer as a vkCmdCopyImage between two framebuffer targets. Returns 1
 * on success (guest VRAM left stale for the destination, like any rendered-to target); 0
 * falls back to the CPU copy in ge.c (readback + memmove + dirty-invalidate). */
static int hook_xfer(uint32_t startdata) {
    if (!s_ready) return 0;
    uint32_t srcBase = (s_ge->xf_src & 0xFFFFF0u) | ((s_ge->xf_srcw & 0xFF0000u) << 8);
    uint32_t dstBase = (s_ge->xf_dst & 0xFFFFF0u) | ((s_ge->xf_dstw & 0xFF0000u) << 8);
    if ((srcBase & 0x0F000000u) != 0x04000000u || (dstBase & 0x0F000000u) != 0x04000000u)
        return 0;                                       /* RAM endpoint: CPU path */
    uint32_t srcStride = s_ge->xf_srcw & 0x7F8u;
    uint32_t dstStride = s_ge->xf_dstw & 0x7F8u;
    uint32_t bpp = (startdata & 1) ? 4 : 2;
    Target *src = target_containing(srcBase & 0x001FFFFFu);
    Target *dst = target_containing(dstBase & 0x001FFFFFu);
    if (!src || !dst || src == dst || !src->gpu_valid) return 0;
    uint32_t bpp_s = src->fmt == 3 ? 4 : 2;
    /* raw-byte copy must match the converted RGBA images texel-for-texel */
    if (src->fmt != dst->fmt || bpp_s != bpp) return 0;
    if (src->stride != srcStride || dst->stride != dstStride) return 0;
    uint32_t soff = ((srcBase & 0x001FFFFFu) - src->fba) / bpp;
    uint32_t doff = ((dstBase & 0x001FFFFFu) - dst->fba) / bpp;
    uint32_t sx = (s_ge->xf_spos & 0x3FFu) + soff % src->stride;
    uint32_t sy = ((s_ge->xf_spos >> 10) & 0x3FFu) + soff / src->stride;
    uint32_t dx = (s_ge->xf_dpos & 0x3FFu) + doff % dst->stride;
    uint32_t dy = ((s_ge->xf_dpos >> 10) & 0x3FFu) + doff / dst->stride;
    uint32_t w = (s_ge->xf_size & 0x3FFu) + 1, h = ((s_ge->xf_size >> 10) & 0x3FFu) + 1;
    if (sx + w > FB_W || dx + w > FB_W || sy + h > FB_H || dy + h > FB_H) return 0;
    if (!dst->gpu_valid && !target_upload(dst)) return 0;   /* seed rows we don't overwrite */
    if (s_nbatch && (s_cur == src || s_cur == dst)) submit_pending();
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, src->img, VK_IMAGE_ASPECT_COLOR_BIT, &src->layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(s_cmd, dst->img, VK_IMAGE_ASPECT_COLOR_BIT, &dst->layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy ic = {0};
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.srcOffset.x = (int32_t)(sx * s_sc); ic.srcOffset.y = (int32_t)(sy * s_sc);
    ic.dstOffset.x = (int32_t)(dx * s_sc); ic.dstOffset.y = (int32_t)(dy * s_sc);
    ic.extent.width = w * s_sc; ic.extent.height = h * s_sc; ic.extent.depth = 1;
    vkCmdCopyImage(s_cmd, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(s_cmd, dst->img, VK_IMAGE_ASPECT_COLOR_BIT, &dst->layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!cmd_submit()) return 0;
    dst->render_gen++;                       /* content changed (snapshot/present tracking) */
    if (dy + h > dst->used_h) dst->used_h = dy + h > FB_H ? FB_H : dy + h;
    dst->lru = s_lru++;
    s_cnt_xferblit++;
    fi_invalidate();                       /* target-to-target blits are not logged */
    return 1;
}

/* ---- GE sync points ------------------------------------------------------------------------ */

void gegpu_flush(const char *reason) {
    if (!s_ready) return;
    if (reason && strcmp(reason, "listend") == 0) { stats_tick(); return; }
    if (reason && strcmp(reason, "xfersrc") == 0) {
        /* GE block transfer is about to READ guest memory: materialize any GPU-resident
         * target overlapping the source rows into guest VRAM (the transfer itself runs on
         * the CPU in ge.c; the destination range is invalidated via vram_dirty after). */
        submit_pending();
        uint32_t srcBase = (s_ge->xf_src & 0xFFFFF0u) | ((s_ge->xf_srcw & 0xFF0000u) << 8);
        if ((srcBase & 0x0F000000u) != 0x04000000u) return;
        uint32_t srcStride = s_ge->xf_srcw & 0x7F8u;
        uint32_t srcY = (s_ge->xf_spos >> 10) & 0x3FFu;
        uint32_t h = ((s_ge->xf_size >> 10) & 0x3FFu) + 1;
        uint32_t a0 = srcBase & 0x001FFFFFu;
        uint32_t bytes = (srcY + h) * (srcStride ? srcStride : 512u) * 4u;  /* conservative */
        for (int i = 0; i < MAX_TGT; i++) {
            Target *t = &s_tgts[i];
            if (!tgt_live(t)) continue;
            if (a0 < t->fba + tgt_len(t) && t->fba < a0 + bytes)
                target_readback(t);
        }
        return;
    }
    if (reason && strcmp(reason, "syncall") == 0) {
        /* debug dumps: materialize every GPU-resident target into guest VRAM */
        submit_pending();
        for (int i = 0; i < MAX_TGT; i++)
            if (tgt_live(&s_tgts[i])) target_readback(&s_tgts[i]);
        return;
    }
    if (reason && strcmp(reason, "loadclut") == 0) {
        /* the CLUT loader is about to READ guest VRAM: materialize any target there */
        uint32_t ca = s_ge->clut_addr & 0x001FFFFFu;
        for (int i = 0; i < MAX_TGT; i++) {
            Target *t = &s_tgts[i];
            if (!tgt_live(t)) continue;
            if (ca < t->fba + tgt_len(t) && t->fba < ca + 2048)
                target_readback(t);
        }
        return;
    }
    submit_pending();
}

/* ---- frame interpolation: matching, reprojection, replay ------------------------------------ */

static uint32_t fi_hash(const uint32_t *k, int n) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) { h ^= k[i]; h *= 16777619u; h ^= h >> 15; }
    return h;
}

/* GE primitive start: register the draw in the frame table (3D only) and make it current. */
static void hook_draw_begin(const GeDrawInfo *d) {
    s_draw_has_prev = !d->through && d->has_prev;
    if (!s_fi_on) { s_fi_draw = -1; return; }
    FiFrame *f = s_fi[s_fi_cur];
    if (d->through || f->nd >= FI_MAX_DRAWS) { s_fi_draw = -1; if (!d->through) fi_invalidate(); return; }
    /* occurrence of this key so far in the frame */
    uint32_t occ = 0;
    for (uint32_t i = fi_hash(d->key, 5) & (FI_HASH - 1);; i = (i + 1) & (FI_HASH - 1)) {
        FiOcc *o = &f->o[i];
        if (!o->n) { memcpy(o->k, d->key, sizeof(o->k)); o->n = 1; occ = 0; break; }
        if (!memcmp(o->k, d->key, sizeof(o->k))) { occ = o->n++; break; }
    }
    FiDraw *x = &f->d[f->nd];
    memcpy(x->m, d->m, sizeof(x->m)); memcpy(x->pv, d->pv, sizeof(x->pv));
    memcpy(x->vp, d->vp, sizeof(x->vp)); memcpy(x->off, d->off, sizeof(x->off));
    memcpy(x->key, d->key, sizeof(x->key)); x->occ = occ; x->has_prev = d->has_prev;
    uint32_t k6[6]; memcpy(k6, d->key, 5 * sizeof(uint32_t)); k6[5] = occ;
    for (uint32_t i = fi_hash(k6, 6) & (FI_HASH - 1);; i = (i + 1) & (FI_HASH - 1)) {
        FiSlot *sl = &f->h[i];
        if (sl->idx < 0) { memcpy(sl->k, k6, sizeof(k6)); sl->idx = f->nd; break; }
    }
    s_fi_draw = f->nd++;
}

static int fi_find(const FiFrame *f, const FiDraw *x) {
    uint32_t k6[6]; memcpy(k6, x->key, 5 * sizeof(uint32_t)); k6[5] = x->occ;
    for (uint32_t i = fi_hash(k6, 6) & (FI_HASH - 1);; i = (i + 1) & (FI_HASH - 1)) {
        const FiSlot *sl = &f->h[i];
        if (sl->idx < 0) return -1;
        if (!memcmp(sl->k, k6, sizeof(k6))) return sl->idx;
    }
}

/* How many draws with this key the frame has. */
static uint32_t fi_count(const FiFrame *f, const uint32_t *key) {
    for (uint32_t i = fi_hash(key, 5) & (FI_HASH - 1);; i = (i + 1) & (FI_HASH - 1)) {
        const FiOcc *o = &f->o[i];
        if (!o->n) return 0;
        if (!memcmp(o->k, key, sizeof(o->k))) return o->n;
    }
}
static int fi_origin(const float *m, float *o) {       /* where a draw's own origin lands (NDC) */
    if (fabsf(m[15]) < 1e-6f) return 0;
    o[0] = m[12] / m[15]; o[1] = m[13] / m[15];
    return 1;
}
static int inv44(const float *m, float *o);
static int fi_flat(const float *pv);
/* Where the previous frame's draws land seen through this frame's camera (NDC): the origin's clip
 * position taken back to the world with the previous main camera, then forward with this frame's.
 * Comparing draws on screen frame against frame paired the wrong ones while the camera
 * turned fast (everything shifts on screen, a neighbour's old place can be nearer), twice as
 * soon with widescreen, which fits twice the view in the same screen (#22, #31: barriers
 * sliding into each other, hair strips and other same-key pieces stretching at 60 fps). With
 * the camera still this is the plain screen origin (menus, #11).
 * The game puts many effects' own transform into the GE view matrix (each lamp's glow, neon signs,
 * smoke), so their pv is another one although they stand in the world. Taken back with their own pv
 * they would all give the object's local origin, the same for every candidate; with the main camera it
 * works for them too, as long as only x, y and w are used (their projection often has another near
 * plane, or pulls them a little forward). They were compared on screen: a turning camera paired a glow
 * with the next lamp's, or with none when their number changed, and it stayed where this frame has it
 * while its lamp was drawn halfway back (#15: things doubling). Some belong to the screen instead (a
 * 3D radar): for these draws the nearer of both places counts. */
static const float *s_fi_pvp, *s_fi_pvc;   /* main cameras of the previous / current frame (fi_replay) */
static int fi_old_match(void) { static int v = -1; if (v < 0) v = getenv("SR_FIOLDMATCH") ? 1 : 0; return v; }   /* tests: on-screen comparison */
static float   s_fi_po[FI_MAX_DRAWS][2];   /* per previous draw: its origin seen through this frame's camera */
static uint8_t s_fi_po_ok[FI_MAX_DRAWS];
static void fi_prev_origins(const FiFrame *prev) {
    const float *p = s_fi_pvp, *c = s_fi_pvc;
    const double a0 = p[0], a1 = p[4], a2 = p[8], b0 = p[1], b1 = p[5], b2 = p[9], c0 = p[3], c1 = p[7], c2 = p[11];
    const double det = a0 * (b1 * c2 - b2 * c1) - a1 * (b0 * c2 - b2 * c0) + a2 * (b0 * c1 - b1 * c0);
    for (int i = 0; i < prev->nd; i++) {
        const float *m = prev->d[i].m;
        s_fi_po_ok[i] = 0;
        if (fabs(det) < 1e-12 || fi_old_match() || fi_flat(prev->d[i].pv)) continue;
        const double x = m[12] - p[12], y = m[13] - p[13], z = m[15] - p[15];
        const double wx = (x * (b1 * c2 - b2 * c1) - a1 * (y * c2 - b2 * z) + a2 * (y * c1 - b1 * z)) / det;
        const double wy = (a0 * (y * c2 - b2 * z) - x * (b0 * c2 - b2 * c0) + a2 * (b0 * z - y * c0)) / det;
        const double wz = (a0 * (b1 * z - y * c1) - a1 * (b0 * z - y * c0) + x * (b0 * c1 - b1 * c0)) / det;
        const double w = c[3] * wx + c[7] * wy + c[11] * wz + c[15];
        if (fabs(w) < 1e-6) continue;
        s_fi_po[i][0] = (float)((c[0] * wx + c[4] * wy + c[8] * wz + c[12]) / w);
        s_fi_po[i][1] = (float)((c[1] * wx + c[5] * wy + c[9] * wz + c[13]) / w);
        s_fi_po_ok[i] = 1;
    }
}
/* How far (squared, NDC) the previous draw j was from x, whose origin is at ox. */
static float fi_dist2(const FiFrame *f, int j, const FiDraw *x, const float *ox) {
    float d = 1e30f, o[2];
    if (s_fi_po_ok[j]) {
        d = (s_fi_po[j][0] - ox[0]) * (s_fi_po[j][0] - ox[0]) + (s_fi_po[j][1] - ox[1]) * (s_fi_po[j][1] - ox[1]);
        if (!memcmp(x->pv, s_fi_pvc, sizeof(x->pv)) && !memcmp(f->d[j].pv, s_fi_pvp, sizeof(x->pv))) return d;
    }
    if (fi_origin(f->d[j].m, o)) d = fminf(d, (o[0] - ox[0]) * (o[0] - ox[0]) + (o[1] - ox[1]) * (o[1] - ox[1]));
    return d;
}
/* Does this draw stand in the world the main camera shows (pvc, its inverse inv)? Then a draw with
 * no partner takes the camera's step. True for the main camera, and for an object's transform put into
 * the view matrix, whatever it turns, moves or scales; the near plane tells the others (radar,
 * models in menus) apart. */
static int fi_in_world(const float *pv, const float *pvc, const float *inv) {
    if (!memcmp(pv, pvc, 16 * sizeof(float))) return 1;
    if (fi_old_match()) return 0;
    float r[4];                            /* last row of inv * pv: (0, 0, 0, 1) for an object's transform */
    for (int c = 0; c < 4; c++) r[c] = inv[3] * pv[c * 4] + inv[7] * pv[c * 4 + 1] + inv[11] * pv[c * 4 + 2] + inv[15] * pv[c * 4 + 3];
    return fabsf(r[0]) < 0.01f && fabsf(r[1]) < 0.01f && r[3] > 0.8f && r[3] < 1.5f;
}
/* The previous frame's draw for x. Draws with the same key are told apart by their order in the
 * frame, but when one of them comes or goes (a blinking "NEW" tag in a menu, issue #11) the
 * order shifts and each gets paired with its neighbour, so the in-between frame drew it halfway
 * to the other's place (scrolling the pause menu moved its rows by two). Take the nearest one
 * on screen instead (up to FI_NEAREST_MAX same-key draws), each
 * previous draw at most once; a draw with no free partner is not interpolated. */
static int s_fi_dbg5 = -1; static unsigned long s_fi_dbg5_n, s_fi_dbg5_diff; static float s_fi_dbg5_old, s_fi_dbg5_newmax;   /* SR_FIDBG5 */
#define FI_NEAREST_MAX 256   /* the pause menu draws 46 rows of text with one key */
static uint8_t s_fi_used[FI_MAX_DRAWS];
/* When the two frames have a different number of draws with this key (a letter of the Game
 * Over title blinking, issue #11), some draw has no true partner, and the nearest free one can
 * be the next letter over: then only a partner in practically the same place counts (the draw
 * is otherwise not moved). FI_SAME_POS is in NDC (2 = screen height): under a pixel at 1x; 0.02
 * still let the Game Over letters' little corner marks swap places. */
#define FI_SAME_POS 0.005f
static int fi_match(const FiFrame *f, const FiFrame *cur, const FiDraw *x) {
    if (s_fi_dbg5 < 0) s_fi_dbg5 = getenv("SR_FIDBG5") ? 1 : 0;
    const uint32_t n = fi_count(f, x->key);
    const int strict = n != fi_count(cur, x->key);
    float ox[2];
    const int have_o = fi_origin(x->m, ox);
    if (n == 0) return -1;
    if ((n == 1 && !strict) || n > FI_NEAREST_MAX || !have_o) {
        const int j = fi_find(f, x);
        if (j < 0 || s_fi_used[j]) return -1;
        if (strict && have_o && fi_dist2(f, j, x, ox) > FI_SAME_POS * FI_SAME_POS) return -1;
        s_fi_used[j] = 1;
        return j;
    }
    FiDraw q = *x;
    int best = -1; float bd = 1e30f;
    int obest = -1; float obd = 1e30f;   /* SR_FIDBG5: what the old on-screen comparison picked */
    for (uint32_t k = 0; k < n; k++) {
        q.occ = k;
        const int j = fi_find(f, &q);
        if (j < 0 || s_fi_used[j]) continue;
        if (s_fi_dbg5) {
            float o2[2];
            if (fi_origin(f->d[j].m, o2)) {
                const float d2 = (o2[0] - ox[0]) * (o2[0] - ox[0]) + (o2[1] - ox[1]) * (o2[1] - ox[1]);
                if (d2 < obd) { obd = d2; obest = j; }
            }
        }
        const float d = fi_dist2(f, j, x, ox);
        if (d < bd) { bd = d; best = j; }
    }
    if (s_fi_dbg5 && n > 1) {
        s_fi_dbg5_n++;
        if (obest != best && best >= 0 && obest >= 0) {
            s_fi_dbg5_diff++;
            const float od2 = fi_dist2(f, obest, x, ox);   /* where the old pick really was */
            if (od2 < 1e30f) {
                s_fi_dbg5_old += sqrtf(od2); if (sqrtf(bd) > s_fi_dbg5_newmax) s_fi_dbg5_newmax = sqrtf(bd);
            }
        }
        if (s_fi_dbg5_n % 5000 == 0) { fprintf(stderr, "FIDBG5 %lu of %lu same-key matches differ from on-screen nearest\n", s_fi_dbg5_diff, 5000UL);
            if (s_fi_dbg5_diff) fprintf(stderr, "FIDBG5   there: new pick up to %.4f away, old pick %.4f away on average (NDC)\n", s_fi_dbg5_newmax, s_fi_dbg5_old / (float)s_fi_dbg5_diff);
            s_fi_dbg5_diff = 0; s_fi_dbg5_old = s_fi_dbg5_newmax = 0.0f; }
    }
    if (best >= 0 && strict && bd > FI_SAME_POS * FI_SAME_POS) best = -1;
    if (best >= 0) s_fi_used[best] = 1;
    return best;
}

static void fi_frame_clear(FiFrame *f) {
    f->nd = 0;
    for (int i = 0; i < FI_HASH; i++) { f->h[i].idx = -1; f->o[i].n = 0; }
}

/* 4x4 column-major inverse (Gauss-Jordan with partial pivoting). Returns 0 if singular. */
static int inv44(const float *m, float *o) {
    double a[4][8];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) { a[r][c] = m[c * 4 + r]; a[r][c + 4] = r == c; }
    }
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-12) return 0;
        if (p != c) for (int k = 0; k < 8; k++) { double t = a[c][k]; a[c][k] = a[p][k]; a[p][k] = t; }
        const double iv = 1.0 / a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] *= iv;
        for (int r = 0; r < 4; r++) if (r != c) {
            const double f = a[r][c];
            if (f != 0.0) for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) o[c * 4 + r] = (float)a[r][c + 4];
    return 1;
}
static void mul44(const float *a, const float *b, float *o) {
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++)
            o[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
}

/* The HUD and the menus are drawn as 3D with an orthographic camera (480 x 272 units): clip w
 * doesn't depend on the position. They are not moved in the in-between frame. Their pieces share
 * keys (icons, frame corners, letters from one texture) and jump by more than their own size, so
 * the matching paired neighbours, and the text, matched by nothing, stayed where it was: the
 * weapon wheel came apart in the frame it slides in or out, the crosshair's dot sat on its ring
 * (issue #15). The game's own 30 steps a second for all of it keeps every panel in one piece.
 * SR_FIHUD=1: moved as before (tests). */
static int fi_flat(const float *pv) {
    static int old = -1; if (old < 0) old = getenv("SR_FIHUD") ? 1 : 0;
    return !old && pv[3] == 0.0f && pv[7] == 0.0f && pv[11] == 0.0f;
}
/* The camera most draws of a frame use (its proj*view); the HUD's only when there is no other. */
static const float *fi_main_pv(const FiFrame *f) {
    int best = -1, bestn = 0;
    const int lim = f->nd < 64 ? f->nd : 64;          /* candidates from the first draws */
    for (int i = 0; i < lim; i++) {
        if (best >= 0 && fi_flat(f->d[i].pv)) continue;
        int n = 0;
        for (int j = 0; j < f->nd; j += (f->nd > 512 ? 4 : 1))
            if (!memcmp(f->d[j].pv, f->d[i].pv, sizeof(f->d[i].pv))) n++;
        if (n > bestn || fi_flat(f->d[best].pv)) { bestn = n; best = i; }
    }
    return best >= 0 ? f->d[best].pv : NULL;
}

/* The game draws Aya and what she carries with another near plane while the camera is close to her
 * (after clearing the depth buffer, so that nothing cuts into her) and goes back to the usual one from
 * one frame to the next. The same place then has quite another depth: put halfway, she was behind the
 * scenery for one in-between frame. A previous frame's matrix is given this frame's near
 * plane (ge.c, transform_vtx_clip, does the same for skinned vertices). m: the draw's previous matrix,
 * pvp / pvc: its view-projection in the previous and the current frame. */
static void fi_same_depth(float *m, const float *pvp, const float *pvc) {
    float s[2], b[2];                      /* clip z = s * clip w + b */
    for (int i = 0; i < 2; i++) {
        const float *p = i ? pvc : pvp;
        const float ww = p[3] * p[3] + p[7] * p[7] + p[11] * p[11];
        if (ww == 0.0f) return;
        s[i] = (p[2] * p[3] + p[6] * p[7] + p[10] * p[11]) / ww;
        b[i] = p[14] - s[i] * p[15];
    }
    if (fabsf(b[1] - b[0]) <= 0.05f * fabsf(b[1])) return;   /* the same one */
    for (int c = 0; c < 4; c++) m[c * 4 + 2] += (s[1] - s[0]) * m[c * 4 + 3];
    m[14] += b[1] - b[0];
}

/* Where a matrix sends a few points around the view, as a screen-scale distance: used to tell
 * smooth motion from a camera cut, where interpolating would show a meaningless in-between. */
static float fi_screen_jump(const float *pa, const float *pb) {
    float ia[16];
    if (!inv44(pa, ia)) return 1e9f;
    static const float probe[3][4] = { { 0, 0, 0.5f, 1 }, { 0.5f, 0.5f, 0.5f, 1 }, { -0.5f, -0.5f, 0.9f, 1 } };
    float worst = 0.0f;
    for (int k = 0; k < 3; k++) {
        /* a clip-space probe of frame a, back to world, into frame b */
        float c[4] = { probe[k][0], probe[k][1], probe[k][2], probe[k][3] }, w[4], cb[4];
        for (int r = 0; r < 4; r++) w[r] = ia[r] * c[0] + ia[4 + r] * c[1] + ia[8 + r] * c[2] + ia[12 + r] * c[3];
        for (int r = 0; r < 4; r++) cb[r] = pb[r] * w[0] + pb[4 + r] * w[1] + pb[8 + r] * w[2] + pb[12 + r] * w[3];
        if (cb[3] <= 1e-4f) return 1e9f;
        const float dx = cb[0] / cb[3] - c[0], dy = cb[1] / cb[3] - c[1];
        const float d = sqrtf(dx * dx + dy * dy);
        if (d > worst) worst = d;
    }
    return worst;                                      /* in NDC units (2 = screen width) */
}

/* Shadow targets: private images the interpolated frame is replayed into, one per target slot.
 * They share the real targets' depth buffers (the real frame is finished when they are used). */
typedef struct {
    VkImage img; VkDeviceMemory mem; VkImageView view; VkImageLayout layout;
    VkDescriptorSet set_n, set_l;
    VkFramebuffer fb; DepthEnt *fb_dep;
} Shadow;
static Shadow s_shadow[MAX_TGT];
static PushVS *s_fi_vs;                    /* per-draw reprojection for the replay */

static Shadow *shadow_get(int i) {
    Shadow *s = &s_shadow[i];
    Target *t = &s_tgts[i];
    if (!t->used || !t->dep) return NULL;
    if (!s->img) {
        if (!make_image(SW, SH, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        &s->img, &s->mem)) { s->img = VK_NULL_HANDLE; return NULL; }
        if (!make_view(s->img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &s->view)) return NULL;
        s->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        s->set_n = make_descriptor(s->view, s_smp_n, s_dpool_fix);
        s->set_l = make_descriptor(s->view, s_smp_l, s_dpool_fix);
    }
    if (!s->fb || s->fb_dep != t->dep) {
        if (s->fb) vkDestroyFramebuffer(s_dev, s->fb, NULL);
        VkImageView views[2] = { s->view, t->dep->view };
        VkFramebufferCreateInfo fbc = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fbc.renderPass = s_rp; fbc.attachmentCount = 2; fbc.pAttachments = views;
        fbc.width = SW; fbc.height = SH; fbc.layers = 1;
        if (vkCreateFramebuffer(s_dev, &fbc, NULL, &s->fb) != VK_SUCCESS) { s->fb = VK_NULL_HANDLE; return NULL; }
        s->fb_dep = t->dep;
    }
    return s;
}

/* Record (into the open command buffer) a copy of target ti as it is now into its shadow, once
 * per frame: the starting point of the replay. Returns 0 if the shadow can't be made. */
static int fi_seed(int ti) {
    if (s_fi_seeded[ti]) return 1;
    Target *rt = &s_tgts[ti];
    Shadow *sh = shadow_get(ti);
    if (!sh || !rt->used) return 0;
    to_layout(s_cmd, rt->img, VK_IMAGE_ASPECT_COLOR_BIT, &rt->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(s_cmd, sh->img, VK_IMAGE_ASPECT_COLOR_BIT, &sh->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy ic = {0};
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.extent.width = SW; ic.extent.height = SH; ic.extent.depth = 1;
    vkCmdCopyImage(s_cmd, rt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sh->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(s_cmd, sh->img, VK_IMAGE_ASPECT_COLOR_BIT, &sh->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s_fi_seeded[ti] = 1;
    return 1;
}

/* Replay the frame just finished into shadow targets, every 3D draw moved to time t between the
 * previous frame (0) and this one (1). Returns the shadow slot holding `disp`, or -1. */
static int fi_replay(Target *disp, float t) {
    FiFrame *cur = s_fi[s_fi_cur], *prev = s_fi[s_fi_cur ^ 1];
    if (!s_fi_ok || !s_fi_prev_ok || !s_fi_nops || !cur->nd) return -1;
    const float *pvc = fi_main_pv(cur), *pvp = fi_main_pv(prev);
    if (!pvc || !pvp) return -1;
    if (fi_screen_jump(pvp, pvc) > 0.6f) return -1;       /* camera cut: nothing in between */
    float cam[16], inv[16];                                /* camera-only step for unmatched draws */
    {
        float mid[16];
        for (int k = 0; k < 16; k++) mid[k] = pvp[k] + (pvc[k] - pvp[k]) * t;
        if (!inv44(pvc, inv)) return -1;
        mul44(mid, inv, cam);
    }
    s_fi_pvp = pvp; s_fi_pvc = pvc;
    memset(s_fi_used, 0, (size_t)prev->nd);
    fi_prev_origins(prev);
    for (int i = 0; i < cur->nd; i++) {
        const FiDraw *x = &cur->d[i];
        PushVS *v = &s_fi_vs[i];
        memset(v, 0, sizeof(*v));
        if (fi_flat(x->pv)) { s_fi_stat[0][2]++; continue; }   /* HUD, menus: drawn as is */
        const int j = fi_match(prev, cur, x), in_world = fi_in_world(x->pv, pvc, inv);
        float R[16];
        int have = 0;
        {   /* SR_FIDBG=1: why draws do (not) match the previous frame */
            static int dbg = -1, nd = 0;
            if (dbg < 0) dbg = getenv("SR_FIDBG") ? 1 : 0;
            if (dbg && nd < 40 && (i % 50) == 0) {
                nd++;
                fprintf(stderr, "FIDBG draw %d key %06x/%u/%u/%06x/%06x occ %u -> prev %d (prev nd %d) jump %.3f\n",
                        i, x->key[0], x->key[1], x->key[2], x->key[3], x->key[4], x->occ, j, prev->nd,
                        j >= 0 ? fi_screen_jump(prev->d[j].m, x->m) : -1.0f);
            }
        }
        float pm[16];                                      /* the partner's matrix */
        if (j >= 0) { memcpy(pm, prev->d[j].m, sizeof(pm)); fi_same_depth(pm, prev->d[j].pv, x->pv); }
        if (j >= 0 && fi_screen_jump(pm, x->m) < 0.6f) {
            float mid[16], ix[16];
            for (int k = 0; k < 16; k++) mid[k] = pm[k] + (x->m[k] - pm[k]) * t;
            if (inv44(x->m, ix)) { mul44(mid, ix, R); have = 1; }
            static int dbg2 = -1;   /* SR_FIDBG2=1: draws that move in the in-between frame */
            if (dbg2 < 0) dbg2 = getenv("SR_FIDBG2") ? 1 : 0;
            if (dbg2 && have) {
                float dev = 0.0f;
                for (int k = 0; k < 16; k++) dev = fmaxf(dev, fabsf(R[k] - ((k % 5) == 0 ? 1.0f : 0.0f)));
                if (dev > 1e-3f) {
                    float a[2] = { 0 }, b[2] = { 0 };
                    fi_origin(x->m, a); fi_origin(prev->d[j].m, b);
                    fprintf(stderr, "FIDBG2 n%lu draw %d key %x/%u/%u/%06x occ %u/%u -> %d occ %u  origin %.3f,%.3f <- %.3f,%.3f dev %.3f\n",
                            (unsigned long)s_cnt_interp, i, x->key[0], x->key[1], x->key[2], x->key[3], x->occ,
                            fi_count(cur, x->key), j, prev->d[j].occ, a[0], a[1], b[0], b[1], dev);
                }
            }
        }
        {   /* matching statistics (stats line): 0 matched, 1 camera only, 2 drawn as is */
            const int skin = ((x->key[0] >> 9) & 3) != 0;
            const int kind = have || (skin && x->has_prev) ? 0 : in_world ? 1 : 2;
            s_fi_stat[skin][kind]++;
        }
        {   /* SR_FIDBG4="x0 x1 y0 y1 [n]" (NDC): every draw whose origin is inside, every n-th (30th) replay */
            static int dbg4 = -1, ev4 = 30; static float bx[4];
            if (dbg4 < 0) { const char *e = getenv("SR_FIDBG4"); dbg4 = e && sscanf(e, "%f %f %f %f %d", &bx[0], &bx[1], &bx[2], &bx[3], &ev4) >= 4; }
            float a[2];
            if (dbg4 && (s_cnt_interp % (unsigned)ev4) == 0 && fi_origin(x->m, a) && a[0] >= bx[0] && a[0] <= bx[1] && a[1] >= bx[2] && a[1] <= bx[3]) {
                float b[2] = { 0, 0 }; if (j >= 0) fi_origin(prev->d[j].m, b);
                fprintf(stderr, "FIDBG4 n%lu draw %d key %x/%u/%u/%06x occ %u/%u prev %u -> %d pocc %d skin %d hp %d have %d world %d o %.4f,%.4f <- %.4f,%.4f (%.4f,%.4f) jump %.3f\n",
                        (unsigned long)s_cnt_interp, i, x->key[0], x->key[1], x->key[2], x->key[3], x->occ, fi_count(cur, x->key),
                        fi_count(prev, x->key), j, j >= 0 ? (int)prev->d[j].occ : -1, ((x->key[0] >> 9) & 3) != 0, x->has_prev, have,
                        in_world, a[0], a[1], b[0], b[1], j >= 0 ? s_fi_po[j][0] : 0.0f, j >= 0 ? s_fi_po[j][1] : 0.0f, j >= 0 ? fi_screen_jump(prev->d[j].m, x->m) : -1.0f);
            }
        }
        /* A skinned draw whose last-frame bones were found (skin_track, ge.c) carries every
         * vertex's previous position, so it moves on its own whether or not the draw matching
         * here paired it. It used to need that pairing too: a running body part never passes the
         * "same place" check used when a key's count changes, so that piece stayed in this
         * frame's pose while the pieces around it moved halfway back, and the seams opened at
         * the hips and shoulders (#22, #31). */
        const int skin_pv = x->has_prev && ((x->key[0] >> 9) & 3);
        {   /* SR_FIDBG6=1: skinned draws with last-frame bones that the draw matching did not pair */
            static int dbg6 = -1, n6 = 0;
            if (dbg6 < 0) dbg6 = getenv("SR_FIDBG6") ? 1 : 0;
            float a[2] = { 0, 0 };
            if (dbg6 && skin_pv && j < 0 && n6 < 400 && fi_origin(x->m, a)) {
                n6++;
                fprintf(stderr, "FIDBG6 n%lu draw %d key %x/%u/%u/%06x occ %u/%u prev %u origin %.3f,%.3f\n",
                        (unsigned long)s_cnt_interp, i, x->key[0], x->key[1], x->key[2], x->key[3], x->occ,
                        fi_count(cur, x->key), fi_count(prev, x->key), a[0], a[1]);
            }
        }
        if (!have && in_world) { memcpy(R, cam, sizeof(R)); have = 1; }
        if (!have && skin_pv) { memset(R, 0, sizeof(R)); R[0] = R[5] = R[10] = R[15] = 1.0f; have = 1; }
        if (!have || x->vp[0] == 0.0f || x->vp[1] == 0.0f || x->vp[2] == 0.0f) continue;   /* drawn as is */
        memcpy(v->R, R, sizeof(R));
        v->vs[0] = x->vp[0]; v->vs[1] = x->vp[1]; v->vs[2] = x->vp[2]; v->vs[3] = 1.0f;
        v->vc[0] = x->vp[3] - x->off[0]; v->vc[1] = x->vp[4] - x->off[1]; v->vc[2] = x->vp[5];
        /* skinned draw whose vertices carry last frame's positions: every vertex moves halfway
         * on its own (limbs too); R stays the fallback for vertices without one */
        if (skin_pv) { v->vs[3] = 2.0f; v->vc[3] = t; }
    }

    /* every target the frame drew into was copied to its shadow before its first draw
     * (fi_seed): the replay starts from exactly what the real frame started from */
    for (int o = 0; o < s_fi_nops; o++)
        if (s_fi_ops[o].type == FI_OP_RENDER && !s_fi_seeded[s_fi_ops[o].tgt]) return -1;
    /* the draws' reprojections go to one half of the instance buffer (entry 0 of each half stays
     * zero); wait if the replay that last used this half may still be running */
    const int slot = s_fivs_slot; s_fivs_slot ^= 1;
    if (s_fivs_ci[slot] >= 0 && s_inflight[s_fivs_ci[slot]])
        VKC(vkWaitForFences(s_dev, 1, &s_fences[s_fivs_ci[slot]], VK_TRUE, UINT64_MAX));
    memcpy(s_fivs_map + (size_t)slot * (FI_MAX_DRAWS + 1) + 1, s_fi_vs, (size_t)cur->nd * sizeof(PushVS));
    const VkDeviceSize vs_off = (VkDeviceSize)slot * (FI_MAX_DRAWS + 1) * sizeof(PushVS);
    if (!cmd_begin()) return -1;
    s_fivs_ci[slot] = s_ci;
    VkDeviceSize zero = 0;
    for (int o = 0; o < s_fi_nops; o++) {
        const FiOp *op = &s_fi_ops[o];
        Shadow *sh = &s_shadow[op->tgt];
        if (op->type == FI_OP_SNAP) {      /* feedback source copy: the shadow if drawn this frame */
            const int sd = s_fi_seeded[op->tgt];
            Target *rt = &s_tgts[op->tgt];
            VkImage src = sd ? sh->img : rt->img;
            VkImageLayout *sl = sd ? &sh->layout : &rt->layout;
            to_layout(s_cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, sl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            to_layout(s_cmd, s_snapimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_snap_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy ic = {0};
            ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ic.srcSubresource.layerCount = 1;
            ic.dstSubresource = ic.srcSubresource;
            ic.extent.width = SW; ic.extent.height = SH; ic.extent.depth = 1;
            vkCmdCopyImage(s_cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_snapimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
            to_layout(s_cmd, s_snapimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_snap_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            to_layout(s_cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, sl, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            continue;
        }
        Target *rt = &s_tgts[op->tgt];
        to_layout(s_cmd, sh->img, VK_IMAGE_ASPECT_COLOR_BIT, &sh->layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        to_layout(s_cmd, rt->dep->img, VK_IMAGE_ASPECT_DEPTH_BIT, &rt->dep->layout,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rbi.renderPass = s_rp; rbi.framebuffer = sh->fb;
        rbi.renderArea.extent.width = SW; rbi.renderArea.extent.height = SH;
        pass_barrier(s_cmd);
    vkCmdBeginRenderPass(s_cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport vp = { 0, 0, (float)SW, (float)SH, 0.0f, 1.0f };
        vkCmdSetViewport(s_cmd, 0, 1, &vp);
        vkCmdBindVertexBuffers(s_cmd, 0, 1, &s_vbuf, &zero);
        vkCmdBindVertexBuffers(s_cmd, 1, 1, &s_fivs_buf, &vs_off);
        vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 1, 1, &s_clut_set, 0, NULL);
        VkPipeline curp = VK_NULL_HANDLE;
        for (uint32_t k = 0; k < op->nb; k++) {
            const Batch *b = &s_fi_b[op->b0 + k];
            VkPipeline p = pipe_get(&b->key);
            if (!p) continue;
            if (p != curp) { vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p); curp = p; }
            VkRect2D sc = { { b->sx * s_sc, b->sy * s_sc }, { (uint32_t)(b->sw * s_sc), (uint32_t)(b->sh * s_sc) } };
            vkCmdSetScissor(s_cmd, 0, 1, &sc);
            vkCmdSetBlendConstants(s_cmd, b->bconst);
            vkCmdPushConstants(s_cmd, s_playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(b->pc), &b->pc);
            /* render-to-texture sources become their shadows */
            VkDescriptorSet ds = b->dset;
            for (int q = 0; q < MAX_TGT; q++) {
                if (!s_tgts[q].used || !s_shadow[q].img || !s_fi_seeded[q]) continue;   /* undrawn: real = start of frame */
                if (ds == s_tgts[q].set_n) { ds = s_shadow[q].set_n; break; }
                if (ds == s_tgts[q].set_l) { ds = s_shadow[q].set_l; break; }
            }
            vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 0, 1, &ds, 0, NULL);
            vkCmdDraw(s_cmd, b->count, 1, b->first, (b->draw >= 0 && b->draw < cur->nd) ? (uint32_t)b->draw + 1 : 0);
        }
        vkCmdEndRenderPass(s_cmd);
        sh->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    cmd_submit();
    s_snap_src = NULL;                     /* the snapshot image now holds shadow content */
    s_cnt_interp++;
    return (int)(disp - s_tgts);
}

/* Frame boundary (sceDisplaySetFrameBuf): replay the finished frame at time t into the shadow
 * targets, then start recording the next frame. Returns the shadow image to show, or NULL. */
void *gegpu_interp_frame(uint32_t fbaddr, int fmt, float t) {
    if (!s_ready || !s_fi_on) return NULL;
    if (s_nbatch) submit_pending();
    uint32_t fba = fbaddr & 0x001FFFFFu;
    Target *disp = NULL;
    for (int i = 0; i < MAX_TGT; i++)
        if (tgt_live(&s_tgts[i]) && s_tgts[i].fba == fba) { disp = &s_tgts[i]; break; }
    int slot = -1;
    if (t >= 0.0f && disp && (int)disp->fmt == (fmt & 3)) {
        int used = 0;
        for (int o = 0; o < s_fi_nops; o++) if (s_fi_ops[o].tgt == (int)(disp - s_tgts)) used = 1;
        if (used) slot = fi_replay(disp, t);
    }
    if (slot < 0) s_cnt_interp_skip++;
    /* next frame */
    s_fi_prev_ok = s_fi_ok && s_fi[s_fi_cur]->nd > 0;
    s_fi_cur ^= 1;
    fi_frame_clear(s_fi[s_fi_cur]);
    s_fi_nops = 0; s_fi_nb = 0;
    memset(s_fi_seeded, 0, sizeof(s_fi_seeded));
    s_fi_draw = -1;
    vring_frame();                         /* restart the vertex ring between frames, not inside one */
    s_fi_ok = 1;
    if (slot < 0) return NULL;
    Shadow *sh = &s_shadow[slot];
    if (!cmd_begin()) return NULL;
    to_layout(s_cmd, sh->img, VK_IMAGE_ASPECT_COLOR_BIT, &sh->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    cmd_submit();
    return (void *)sh->img;
}

int gegpu_interp_enabled(void) { return s_ready && s_fi_on; }

/* Switch interpolation on or off at a frame boundary (settings menu). */
void gegpu_interp_set(int on) {
    on = on && s_fi_mem;
    if (on && !s_fi_on) {                  /* start recording with a clean slate */
        fi_frame_clear(s_fi[0]); fi_frame_clear(s_fi[1]);
        memset(s_fi_seeded, 0, sizeof(s_fi_seeded));
        s_fi_nops = 0; s_fi_nb = 0; s_fi_prev_ok = 0;
    }
    s_fi_on = on;
    s_fi_ok = 0;                           /* the frame in progress started unrecorded */
    s_fi_draw = -1;
}

/* Hand a shadow image returned by gegpu_interp_frame to the presenter. */
int gegpu_present_interp(void *img) {
    if (!img) return -1;
    {   /* SR_SLOWINTERP=<ms>: every in-between frame costs this much more (a slow GPU, for tests) */
        static int ms = -1;
        if (ms < 0) { const char *e = getenv("SR_SLOWINTERP"); ms = e ? atoi(e) : 0; }
        if (ms > 0) Sleep((DWORD)ms);
    }
    { extern int g_sdl3vk_mid; g_sdl3vk_mid = 1; }   /* shotseq names it as an in-between frame */
    const int r = sdl3vk_present_image(img);
    { extern int g_sdl3vk_mid; g_sdl3vk_mid = 0; }
    return r;
}

/* Present: hand the GPU image straight to the swapchain. Returns 0 if this address is
 * not GPU-resident (CPU-written movie frames, pre-GPU content) — caller uses the
 * guest-VRAM path. */
int gegpu_present(uint32_t fbaddr, int fmt, uint32_t stride) {
    (void)stride;
    if (!s_ready) return -1;
    stats_tick();
    uint32_t fba = fbaddr & 0x001FFFFFu;
    Target *t = NULL;
    for (int i = 0; i < MAX_TGT; i++)
        if (tgt_live(&s_tgts[i]) && s_tgts[i].fba == fba) { t = &s_tgts[i]; break; }
    if (!t || !t->gpu_valid || (int)t->fmt != (fmt & 3)) { s_cnt_present_cpu++; return -1; }
    if (t == s_cur && s_nbatch) submit_pending();
    if (!s_fi_on && !s_nbatch) vring_frame();   /* (with interpolation: gegpu_interp_frame) */

    static int safe = -1;
    if (safe < 0) { const char *sv = getenv("SR_GPU_SAFE"); safe = (sv && sv[0] && strcmp(sv, "0") != 0) ? 1 : 0; }
    if (safe) target_readback(t);         /* keep guest VRAM current (A/B compare, debug) */

    if (t->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        if (!cmd_begin()) return -1;
        to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (!cmd_submit()) return -1;
    }
    s_cnt_present_gpu++;
    return sdl3vk_present_image((void *)t->img);
}

/* ---- init ----------------------------------------------------------------------------------- */

static const GeGpuHooks k_hooks = {
    hook_tri, hook_sprite, hook_line, hook_point, gegpu_flush, hook_vram_dirty, hook_xfer, hook_vram_read, hook_draw_begin,
};

int gegpu_init(void) {
    Sdl3VkInfo vi;
    if (!sdl3vk_get_vk(&vi)) { fprintf(stderr, "gegpu: sdl3vk not initialized\n"); return 0; }
    s_pdev  = (VkPhysicalDevice)vi.physical;
    s_dev   = (VkDevice)vi.device;
    s_queue = (VkQueue)vi.queue;
    s_ge    = ge_state_ptr();
    s_zbuf  = ge_zbuf_ptr();
    {
        const char *lg = getenv("SR_GPU_LOG");
        s_log = (lg && lg[0] && strcmp(lg, "0") != 0) ? 1 : 0;
    }

    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = vi.queue_family;
    VKC(vkCreateCommandPool(s_dev, &cpi, NULL, &s_pool));
    VkCommandBufferAllocateInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbi.commandPool = s_pool; cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbi.commandBufferCount = CMD_RING;
    VKC(vkAllocateCommandBuffers(s_dev, &cbi, s_cmds));
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    for (int i = 0; i < CMD_RING; i++) VKC(vkCreateFence(s_dev, &fci, NULL, &s_fences[i]));
    s_cmd = s_cmds[0];

    /* render pass: LOAD/STORE both attachments; color ends SHADER_READ_ONLY so finished
     * targets are always samplable/presentable, depth stays an attachment */
    VkAttachmentDescription at[2] = {0};
    at[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    at[0].samples = VK_SAMPLE_COUNT_1_BIT;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    at[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    at[1] = at[0];
    at[1].format = VK_FORMAT_D16_UNORM;
    at[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference zref = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = {0};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1; sub.pColorAttachments = &cref;
    sub.pDepthStencilAttachment = &zref;
    VkRenderPassCreateInfo rpc = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpc.attachmentCount = 2; rpc.pAttachments = at;
    rpc.subpassCount = 1; rpc.pSubpasses = &sub;
    VKC(vkCreateRenderPass(s_dev, &rpc, NULL, &s_rp));

    if (!make_buffer(MAX_VERTS * sizeof(GpuVert), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                     &s_vbuf, &s_vbuf_m, (void **)&s_vmap)) return 0;
    if (!make_buffer(2 * (FI_MAX_DRAWS + 1) * sizeof(PushVS), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                     &s_fivs_buf, &s_fivs_m, (void **)&s_fivs_map)) return 0;
    memset(s_fivs_map, 0, 2 * (FI_MAX_DRAWS + 1) * sizeof(PushVS));
    if (!make_buffer(1u << 20, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     &s_xfer, &s_xfer_m, &s_xfer_map)) return 0;
    if (!make_buffer(UP_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     &s_up, &s_up_m, (void **)&s_up_map)) return 0;

    VkDescriptorSetLayoutBinding db = {0};
    db.binding = 0; db.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    db.descriptorCount = 1; db.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dlc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dlc.bindingCount = 1; dlc.pBindings = &db;
    VKC(vkCreateDescriptorSetLayout(s_dev, &dlc, NULL, &s_dlayout));

    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_TEX };
    VkDescriptorPoolCreateInfo dpc = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpc.maxSets = MAX_TEX; dpc.poolSizeCount = 1; dpc.pPoolSizes = &dps;
    dpc.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;   /* LRU eviction */
    VKC(vkCreateDescriptorPool(s_dev, &dpc, NULL, &s_dpool_tex));
    VkDescriptorPoolSize dpsf = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * MAX_TGT + 4 };   /* targets, their interpolation shadows, fixed sets */
    dpc.maxSets = 4 * MAX_TGT + 4; dpc.pPoolSizes = &dpsf;
    dpc.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    VKC(vkCreateDescriptorPool(s_dev, &dpc, NULL, &s_dpool_fix));

    /* push constants: fragment state only (80 bytes; the frame-interpolation reprojection is an
     * instance-rate vertex buffer, since 128 bytes is all some GPUs allow) */
    {
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(s_pdev, &pp);
        if (pp.limits.maxPushConstantsSize < sizeof(PushPC))
            fprintf(stderr, "gegpu: maxPushConstantsSize %u < %u: renderer unavailable\n",
                    pp.limits.maxPushConstantsSize, (unsigned)sizeof(PushPC));
    }
    VkPushConstantRange pcr[1] = { { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushPC) } };
    VkPipelineLayoutCreateInfo plc = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorSetLayout sets[2] = { s_dlayout, s_dlayout };   /* texture, depal palettes */
    plc.setLayoutCount = 2; plc.pSetLayouts = sets;
    plc.pushConstantRangeCount = 1; plc.pPushConstantRanges = pcr;
    VKC(vkCreatePipelineLayout(s_dev, &plc, NULL, &s_playout));

    VkShaderModuleCreateInfo smc = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smc.codeSize = sizeof(k_vert_spv); smc.pCode = k_vert_spv;
    VKC(vkCreateShaderModule(s_dev, &smc, NULL, &s_vs));
    extern int sdl3vk_dual_src;
    if (sdl3vk_dual_src) { smc.codeSize = sizeof(k_frag_dual_spv); smc.pCode = k_frag_dual_spv; }
    else { smc.codeSize = sizeof(k_frag_spv); smc.pCode = k_frag_spv; }
    VKC(vkCreateShaderModule(s_dev, &smc, NULL, &s_fs));

    /* shared clamp samplers (render-target sampling + snapshot) */
    {
        VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sci.magFilter = VK_FILTER_NEAREST; sci.minFilter = VK_FILTER_NEAREST;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VKC(vkCreateSampler(s_dev, &sci, NULL, &s_smp_n));
        sci.magFilter = VK_FILTER_LINEAR; sci.minFilter = VK_FILTER_LINEAR;
        VKC(vkCreateSampler(s_dev, &sci, NULL, &s_smp_l));
    }

    /* 1x1 white texture for untextured draws */
    {
        uint32_t white = 0xFFFFFFFFu;
        if (!tex_make(&white, 1, 1, 0, 1, 1, &s_white, &s_white_mem, &s_white_view, &s_white_smp))
            return 0;
        s_white_set = make_descriptor(s_white_view, s_white_smp, s_dpool_fix);
        if (!s_white_set) return 0;
    }

    s_sc = sdl3vk_render_scale();
    if (s_sc > 1) {
        if (!make_image(FB_W, FB_H, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        &s_rsimg, &s_rsimg_mem)) return 0;
    }
    fprintf(stderr, "gegpu: internal resolution %ux%u (scale %d)\n", DRAW_W * s_sc, FB_H * s_sc, s_sc);

    /* frame interpolation (graphics.cfg frame_interpolation=1, or SR_INTERP=1/0) */
    {
        const char *e = getenv("SR_INTERP");
        s_fi[0] = (FiFrame *)calloc(1, sizeof(FiFrame));
        s_fi[1] = (FiFrame *)calloc(1, sizeof(FiFrame));
        s_fi_b = (Batch *)malloc(FI_MAX_BATCH * sizeof(Batch));
        s_fi_vs = (PushVS *)malloc(FI_MAX_DRAWS * sizeof(PushVS));
        s_fi_mem = s_fi[0] && s_fi[1] && s_fi_b && s_fi_vs;
        gegpu_interp_set(e && e[0] ? (e[0] != '0') : sdl3vk_cfg_get("frame_interpolation", 1));
        fprintf(stderr, "gegpu: frame interpolation %s\n", s_fi_on ? "on (60 fps output)" : "off");
    }

    /* snapshot image for feedback (self-sampling) draws */
    if (!make_image(SW, SH, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    &s_snapimg, &s_snapimg_mem)) return 0;
    if (!make_view(s_snapimg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &s_snap_view)) return 0;
    s_snap_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    s_snap_n = make_descriptor(s_snap_view, s_smp_n, s_dpool_fix);
    s_snap_l = make_descriptor(s_snap_view, s_smp_l, s_dpool_fix);
    if (!s_snap_n || !s_snap_l) return 0;

    /* palette rows for depal draws; row contents are defined before any draw reads them */
    if (!make_image(CLUT_W, CLUT_ROWS, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    &s_clutimg, &s_clutimg_mem)) return 0;
    if (!make_view(s_clutimg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &s_clut_view)) return 0;
    s_clut_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, s_clutimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_clut_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!cmd_submit_wait()) return 0;
    s_clut_set = make_descriptor(s_clut_view, s_smp_n, s_dpool_fix);
    if (!s_clut_set) return 0;

    s_ready = 1;
    ge_set_gpu_hooks(&k_hooks);
    fprintf(stderr, "gegpu: full GPU GE active (persistent targets, no software fallback)\n");
    return 1;
}

void gegpu_shutdown(void) {
    if (!s_ready) return;
    submit_pending();
    ge_set_gpu_hooks(NULL);
    s_ready = 0;
    vkDeviceWaitIdle(s_dev);
    /* process exit follows immediately; Vulkan objects die with the device */
}
