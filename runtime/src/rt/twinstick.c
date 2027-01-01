/* Twin-stick camera: the PC right stick orbits the gameplay camera.
 *
 * The game has several camera objects with a common layout (from a base pointer B: eye at
 * B+0x10, target at B+0x20, up at B+0x30, then pitch/yaw/distance and fov). Every frame the
 * camera controller writes a fresh eye into them from its own state, so writing angles directly
 * is undone within the frame. Instead the right stick accumulates an orbit offset here, and two
 * hooks in the game's own camera code (versions/<game>.toml [hooks]) rotate a freshly written
 * eye around its target by that offset:
 *   - camera_derive (pitch/yaw/distance from eye and target) for the logic camera behind
 *     camera_ptr, whose derived angles the game uses;
 *   - camera_copy (dst = a0, src = a1), which fills the rendered view camera (viewcam_ptr) from
 *     another camera every frame: its source is rotated just before the copy.
 * The game's own camera logic, lock-on and aim run unchanged underneath (PLAN.md: free orbit).
 * Camera cuts (a new view-camera source, or a target/eye jump) reset the offset; the game's
 * aim camera is one of them. L aims along Aya's facing, so pressing it with the camera turned
 * first turns her to the camera's direction through the game's own movement input.
 *
 * SR_TWINSTICK=0 disables it. Sensitivity and inversion live in twinstick.cfg (see below);
 * the - and = keys adjust sensitivity in game.
 *
 * Modern style (style=1, Esc menu "Camera style"): the camera holds an absolute direction set
 * by the mouse / right stick instead of an offset from the game's follow camera, so it doesn't
 * swing behind Aya when she runs; both cameras get that direction (W walks where you look). The
 * rendered view is also moved over Aya's shoulder: closer, eye and target shifted to the side
 * (only the view camera's source, so the game's logic camera keeps its own distance). A camera
 * cut or a special camera (aim, Overdive) takes the direction from the game's camera again.
 *
 * Free aim (free_aim=1, Esc menu "Free aim"; both styles). The game itself has none: pressing L
 * latches the aim direction (a unit vector in Aya's object) to her facing, the stick then
 * strafes, and her aim point, the aim camera and the crosshair all follow that latched vector.
 * While L is held the runtime writes its own direction there and sets her facing to match where
 * the game turns it into her root matrix (hook mat_from_yaw, versions/<game>.toml), so she, the
 * camera, the crosshair and the shots turn together. It starts where the camera looked when L
 * was pressed (no wait for Aya to turn first); the mouse / right stick move it left/right and
 * up/down while aiming. When L is released the game keeps her facing from the matrix.
 */

#define _CRT_SECURE_NO_WARNINGS
#include "recomp.h"
#include "game_addrs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
/* Left stick setting id: kept out of recomp.h, which is part of the kit (a change there would
 * make every player prepare the game again). */
#ifndef SR_TS_ANALOG_MOVE
#define SR_TS_ANALOG_MOVE (SR_TS_FREE_AIM + 1)
#define SR_TS_SENSITIVITY_Y (SR_TS_FREE_AIM + 2)   /* up/down camera speed (#31) */
#endif

float g_script_rx = 0.0f, g_script_ry = 0.0f;   /* SR_PADSCRIPT right-stick override */

static float rdf(uint32_t a) { uint32_t w = MEM_R32(a); float f; memcpy(&f, &w, 4); return f; }
static void wrf(uint32_t a, float f) { uint32_t w; memcpy(&w, &f, 4); MEM_W32(a, w); }

/* Turn rates at full deflection and sensitivity 1, in radians per second of real time (so
 * the feel doesn't depend on how often the game reads the pad): about 120 and 70 degrees
 * a second. Stick deflection goes through a squared response curve, so small pushes give
 * fine control and only a full push turns at the full rate. */
#define YAW_RATE   2.1f
#define PITCH_RATE 1.2f
#define SMOOTH_S   0.03f    /* time constant of the turn-speed smoothing (seconds); 0.06 felt late (issue #20) */
/* Limits on the final elevation of the eye above the target (radians). */
#define ELEV_MIN (-0.35f)   /* a little below the target */
#define ELEV_MAX (1.2f)     /* high overhead */
#define FLOOR_CLEAR 20.0f   /* the eye stays this far above the floor under Aya (game units) */

/* Settings, kept in twinstick.cfg next to the executable's working directory:
 *   sensitivity=1.0   (the - and = keys change it in game, 0.2 to 4)
 *   invert_x=0
 *   invert_y=0
 * SR_TWINSTICK_SPEED overrides the saved sensitivity for one run. */
/*   recenter=1        (ease the camera back behind Aya once the right stick is released)
 *   recenter_delay=0.8  (seconds without right-stick input before it starts while Aya walks)
 *   recenter_delay_still=2.0  (the same when the left stick is idle: Liberation dashes, fights)
 * R3 (right stick click) or O snaps the camera back behind Aya at once. */
#define CFG_FILE "twinstick.cfg"
#define RECENTER_TC 0.35f   /* time constant of the recentre ease (seconds) */
#define SNAP_TC     0.08f   /* the same for an R3 / O reset */
#define SENS_MIN 0.2f
#define SENS_MAX 4.0f

/* Modern style framing, relative to the game's follow distance */
#define MODERN_DOLLY  0.70f   /* eye this much of the game's distance from the target */
#define MODERN_SIDE   0.22f   /* eye and target moved this much of the distance to the side */
#define MODERN_RAISE  0.06f   /* target raised a little: Aya's shoulder, not her waist */
/* The game's aim camera looks this much to the left of Aya's facing (radians, measured: the
 * same at every facing), so a turn that puts the crosshair on a direction sets her facing a
 * little to the right of it, as the game itself does. */
#define AIM_CAM_OFF   0.0594f
#define AIM_PITCH_MAX 0.9f      /* free aim up / down limit (radians) */
#define MODERN_AIM_GAIN 9.0f  /* mouse radians per pad sample -> aim stick deflection (x4 when steady) */

static int s_on = -1;
static int s_style = 0;                              /* 0 classic orbit, 1 modern (over the shoulder), 2 centred */
static int s_abs_valid = 0;                          /* modern: direction taken from the game yet */
static float s_abs_yaw = 0.0f, s_abs_elev = 0.0f;    /* modern: where the camera looks from */
static float s_speed = 1.0f;
static float s_speed_y = -1.0f;                     /* up/down (right stick, aim pitch); -1: as s_speed (older cfg) */
static int s_inv_x = 0, s_inv_y = 0;
static int s_recenter = 1;
static float s_recenter_delay = 0.8f, s_recenter_delay_still = 2.0f;
static int s_snap = 0;                               /* R3 / O reset in progress */
static float s_idle_s = 0.0f;                        /* time since the right stick was last used */
static int s_moving = 0;                             /* left stick pushed (last pad sample) */
static unsigned s_pose_tick = 0;                     /* pad read when the game last built Aya's aim pose */
static int s_in_on = 0;                              /* easing into the game's camera (L, no aim) */
static unsigned s_rel_tick = 0;                      /* and last let go */
static unsigned s_l_tick = 0;                        /* pad read when L was last pressed */
static int s_l_noaim = 0;                            /* L held where Aya can't aim (no aim pose came) */
static int s_noaim_area = 0;                         /* the last L here built no aim pose */
#define NOAIM_TICKS 9                                /* pad reads (30 Hz) the aim gets to show up (it takes 6) */
static float s_press_face[7];                        /* Aya's facing and matrix rows when L was pressed */
static int s_press_face_ok = 0, s_latched = 0;       /* ... and whether the early aim latch turned her */
static int s_btn_special = 0;                        /* L or Triangle held (aim / Overdive view) */
static uint32_t s_gun_tick = 0;                      /* last pad read with a vehicle's gun camera on */
static int s_suspended = 0;                          /* a special camera is live: no orbit */
static float s_yaw_off = 0.0f, s_pitch_off = 0.0f;   /* accumulated right-stick orbit */
static float s_yaw_vel = 0.0f, s_pitch_vel = 0.0f;   /* smoothed turn speed (rad/s) */
static unsigned s_ticks = 0, s_hook_tick = 0;        /* pad reads, and the last one with a camera hook */
static int s_free_aim = 1;                           /* free aim on */
static int s_analog_move = 1;                        /* full analog running direction */
static int s_aiming = 0;                             /* L reaches the game (last pad sample) */
static int s_aim_pending = 0;                        /* L just pressed: the turn is set on the next pose */
static float s_aim_look = 0.0f;                      /* where the view looked when L was pressed */
static int s_aim_active = 0;                         /* free aim sets Aya's facing */
static int s_aim_moved = 0;                          /* the mouse / right stick moved the aim (this L press) */
#define LOCK_BREAK 0.06f                             /* turn that drops the game's lock-on (radians) ... */
#define LOCK_BREAK_TC 0.5f                           /* ... within about this many seconds */
#define LOCK_FOLLOW 1.3f                             /* following the enemy is no turn away from it: up to this much of its own, */
#define LOCK_LATE   0.3f                             /* ... this much later (seconds) */
#define AIM_CARRY  24                                /* pad reads a camera turn may run on into the aim */
static int s_aim_carry = 0;                          /* ... which is not aiming by hand yet */
static int s_aim_stick = 0;                          /* this aim ignores free aim: feed the stick instead */
static float s_aim_yaw = 0.0f;                       /* the facing it sets (radians, look convention) */
static float s_aim_pitch = 0.0f;                     /* and the aim's elevation (radians, up > 0) */
static float s_view_look = 0.0f;                     /* the view camera's look direction (yaw) */
static int s_view_look_ok = 0;
static uint32_t s_aya = 0;                           /* Aya's object (hook player_pose) */
static unsigned s_aya_tick = 0;                      /* pad read of the last player_pose call */
/* The game runs player_pose every frame where Aya plays normally; where it doesn't (the Overdive
 * Room, safe rooms) the object we know may be stale: leave it alone. */
static int aya_live(void) { return s_aya && s_aya_tick && s_ticks - s_aya_tick <= 4; }
/* Aya is really aiming (Aya + 0x1580: 2 with every weapon tried, 0 otherwise). Where she can't
 * aim (a corridor in scene 35, safe rooms) the game still builds her pose with mat_from_yaw
 * while she walks with L held, so that alone took L as aiming (issue #26: free aim turned her to
 * the camera and the stick fallback gave the right stick to her movement). */
static int aim_flag(void) { return aya_live() && MEM_R32(s_aya + 0x1580u) - 1u < 0xFFFFu; }   /* (garbage while a scene loads) */
static int s_aim_cam = 0;                            /* this L press: the game's aim camera has come on */
static int locked_on(void) { return aya_live() && MEM_R32(s_aya + 0x434u) != 0xFFFFFFFFu; }   /* never where she can't aim */

/* The eye we last wrote into each camera object, so a second pass in the same frame (the
 * game calls these routines more than once) doesn't rotate it again. */
#define MAX_CAMS 8
static struct { uint32_t base; float eye[3]; } s_last[MAX_CAMS];

static void cfg_save(void) {
    FILE *f = fopen(CFG_FILE, "w");
    if (!f) return;
    fprintf(f, "sensitivity=%.2f\nsensitivity_y=%.2f\ninvert_x=%d\ninvert_y=%d\nrecenter=%d\nrecenter_delay=%.2f\nrecenter_delay_still=%.2f\nstyle=%d\nfree_aim=%d\nanalog_move=%d\n",
            s_speed, s_speed_y, s_inv_x, s_inv_y, s_recenter, s_recenter_delay, s_recenter_delay_still, s_style, s_free_aim, s_analog_move);
    fclose(f);
}

static void init_once(void) {
    if (s_on >= 0) return;
    const char *e = getenv("SR_TWINSTICK");
    s_on = !(e && e[0] == '0');
    FILE *f = fopen(CFG_FILE, "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            float v;
            if (sscanf(line, "sensitivity_y=%f", &v) == 1) s_speed_y = v;
            else if (sscanf(line, "sensitivity=%f", &v) == 1) s_speed = v;
            else if (sscanf(line, "invert_x=%f", &v) == 1) s_inv_x = v != 0.0f;
            else if (sscanf(line, "invert_y=%f", &v) == 1) s_inv_y = v != 0.0f;
            else if (sscanf(line, "recenter_delay_still=%f", &v) == 1) s_recenter_delay_still = v;
            else if (sscanf(line, "recenter_delay=%f", &v) == 1) s_recenter_delay = v;
            else if (sscanf(line, "recenter=%f", &v) == 1) s_recenter = v != 0.0f;
            else if (sscanf(line, "style=%f", &v) == 1) s_style = v >= 2.0f ? 2 : v != 0.0f;
            else if (sscanf(line, "free_aim=%f", &v) == 1) s_free_aim = v != 0.0f;
            else if (sscanf(line, "analog_move=%f", &v) == 1) s_analog_move = v != 0.0f;
        }
        fclose(f);
        if (s_speed_y < 0.0f) s_speed_y = s_speed;   /* older file: up/down as fast as before */
        cfg_save();                                  /* add keys missing from older files */
    } else {
        s_speed_y = s_speed;
        cfg_save();                                  /* write the defaults so they can be edited */
    }
    { const char *st = getenv("SR_CAMSTYLE"); if (st) { s_style = atoi(st); if (s_style < 0 || s_style > 2) s_style = 1; } }   /* tests */
    { const char *fa = getenv("SR_FREEAIM"); if (fa) s_free_aim = atoi(fa) != 0; }
    { const char *am = getenv("SR_ANALOGMOVE"); if (am) s_analog_move = atoi(am) != 0; }
    const char *sp = getenv("SR_TWINSTICK_SPEED");
    if (sp) s_speed = (float)atof(sp);
    if (!(s_speed >= SENS_MIN)) s_speed = SENS_MIN;
    if (s_speed > SENS_MAX) s_speed = SENS_MAX;
    { const char *sy = getenv("SR_TWINSTICK_SPEED_Y"); if (sy) s_speed_y = (float)atof(sy); }   /* tests */
    if (s_speed_y < 0.0f) s_speed_y = s_speed;
    if (!(s_speed_y >= SENS_MIN)) s_speed_y = SENS_MIN;
    if (s_speed_y > SENS_MAX) s_speed_y = SENS_MAX;
}

/* Settings for the in-game menu (gui.c). Changes are saved to twinstick.cfg at once. */
float sr_twinstick_setting(int id) {
    init_once();
    switch (id) {
    case SR_TS_SENSITIVITY: return s_speed;
    case SR_TS_SENSITIVITY_Y: return s_speed_y;
    case SR_TS_INVERT_X:    return (float)s_inv_x;
    case SR_TS_INVERT_Y:    return (float)s_inv_y;
    case SR_TS_RECENTER:    return (float)s_recenter;
    case SR_TS_TURNING:     return (s_yaw_vel != 0.0f || s_pitch_vel != 0.0f) ? 1.0f : 0.0f;
    case SR_TS_MOVING:      return (float)s_moving;
    case SR_TS_STYLE:       return (float)s_style;
    case SR_TS_FREE_AIM:    return (float)s_free_aim;
    case SR_TS_ANALOG_MOVE: return (float)s_analog_move;
    default:                return 0.0f;
    }
}
void sr_twinstick_set(int id, float v) {
    init_once();
    switch (id) {
    case SR_TS_SENSITIVITY: s_speed = v < SENS_MIN ? SENS_MIN : v > SENS_MAX ? SENS_MAX : v; break;
    case SR_TS_SENSITIVITY_Y: s_speed_y = v < SENS_MIN ? SENS_MIN : v > SENS_MAX ? SENS_MAX : v; break;
    case SR_TS_INVERT_X:    s_inv_x = v != 0.0f; break;
    case SR_TS_INVERT_Y:    s_inv_y = v != 0.0f; break;
    case SR_TS_RECENTER:    s_recenter = v != 0.0f; break;
    case SR_TS_STYLE:       s_style = v >= 2.0f ? 2 : v != 0.0f; s_abs_valid = 0; s_yaw_off = s_pitch_off = 0.0f; break;
    case SR_TS_FREE_AIM:    s_free_aim = v != 0.0f; break;
    case SR_TS_ANALOG_MOVE: s_analog_move = v != 0.0f; break;
    default: return;
    }
    cfg_save();
}

/* The direction her shots take, yaw and pitch: from her gun to her aim point (on a lock-on, the enemy). */
static void gun_dir(float d[2]) {
    const float x = rdf(s_aya + 0x1340u) - rdf(s_aya + 0x2f0u), y = rdf(s_aya + 0x1344u) - rdf(s_aya + 0x2f4u), z = rdf(s_aya + 0x1348u) - rdf(s_aya + 0x2f8u);
    d[0] = atan2f(x, z); d[1] = atan2f(y, sqrtf(x * x + z * z));
}
/* The aim direction the game latched when L was pressed (Aya + 0x13a0, a copy at +0x13b0; unit vector):
 * her aim point, the aim camera and so the crosshair follow it. */
static void aim_latch(void) {
    const float cp = cosf(s_aim_pitch), dx = sinf(s_aim_yaw) * cp, dy = sinf(s_aim_pitch), dz = cosf(s_aim_yaw) * cp;
    for (uint32_t o = 0x13a0; o <= 0x13b0; o += 0x10) { wrf(s_aya + o, dx); wrf(s_aya + o + 4, dy); wrf(s_aya + o + 8, dz); }
}
/* Did the player turn the aim away from the locked enemy? Counted as a net turn: the twitching of a
 * hand on the mouse is no turn, but its path alone came to LOCK_BREAK within half a second. And a turn
 * that goes along with the enemy's own is following it: a player who kept the mouse on a leaping or
 * flying enemy lost the lock within a second, though the lock had turned her already. The hand comes
 * a little after the enemy and goes a little too far: anything between not moving at all and
 * LOCK_FOLLOW times where the enemy was in the last LOCK_LATE seconds is still with it. */
static struct { float you[2], enemy[2], at[2], past[16][2], age[16]; uint32_t who; int n; } s_turn = { .who = 0xFFFFFFFFu };   /* yaw, pitch; this L press */
static void turn_reset(void) { memset(&s_turn, 0, sizeof(s_turn)); s_turn.who = 0xFFFFFFFFu; }
static int turned_away(float dyaw, float dpitch, float dt) {
    const float d[2] = { dyaw, dpitch }, k = expf(-dt / LOCK_BREAK_TC);
    const uint32_t who = locked_on() ? MEM_R32(s_aya + 0x434u) : 0xFFFFFFFFu;
    float at[2] = { 0.0f, 0.0f }, sum = 0.0f;
    if (who != 0xFFFFFFFFu) gun_dir(at);
    const int now = s_turn.n++ & 15;
    for (int i = 0; i < 16; i++) s_turn.age[i] += dt;
    s_turn.age[now] = 0.0f;
    for (int i = 0; i < 2; i++) {
        float e = who != 0xFFFFFFFFu && who == s_turn.who ? at[i] - s_turn.at[i] : 0.0f, lo = 0.0f, hi = 0.0f;
        e = atan2f(sinf(e), cosf(e));
        if (fabsf(e) > 0.5f) e = 0.0f;               /* not a move: the lock's first frame */
        s_turn.at[i] = at[i];
        s_turn.you[i] = s_turn.you[i] * k + d[i];
        s_turn.past[now][i] = s_turn.enemy[i] = s_turn.enemy[i] * k + e;
        for (int j = 0; j < 16; j++) if (s_turn.age[j] <= LOCK_LATE) { lo = fminf(lo, s_turn.past[j][i]); hi = fmaxf(hi, s_turn.past[j][i]); }
        const float off = s_turn.you[i] - fmaxf(LOCK_FOLLOW * lo, fminf(LOCK_FOLLOW * hi, s_turn.you[i]));
        sum += off * off;
    }
    s_turn.who = who;
    return sum > LOCK_BREAK * LOCK_BREAK;
}

static void own_restore(void);
static double now_s(void) {
    struct timespec ts; timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Once per controller read: integrate the right stick into the orbit offset. */
void sr_twinstick_tick(void) {
    init_once();
    if (!s_on) return;
    static double last = 0.0;
    const double t = now_s();
    float dt = last > 0.0 ? (float)(t - last) : 0.0f;
    last = t;
    if (dt > 0.1f) dt = 0.1f;                        /* a hitch must not become a big jump */

    if (gui_on()) {
        const int steps = gui_sens_steps();
        if (steps) {
            s_speed *= powf(1.15f, (float)steps);    /* the shortcut changes both, keeping their ratio */
            s_speed_y *= powf(1.15f, (float)steps);
            if (s_speed < SENS_MIN) s_speed = SENS_MIN;
            if (s_speed > SENS_MAX) s_speed = SENS_MAX;
            if (s_speed_y < SENS_MIN) s_speed_y = SENS_MIN;
            if (s_speed_y > SENS_MAX) s_speed_y = SENS_MAX;
            cfg_save();
            fprintf(stderr, "twinstick: camera sensitivity %.2f, up/down %.2f\n", s_speed, s_speed_y);
        }
    }
    /* Only while the gameplay camera is live (its hooks ran within the last few frames):
     * a stick push during a movie or menu must not bank an offset for later. */
    own_restore();
    if (++s_ticks - s_hook_tick > 4) { s_yaw_vel = s_pitch_vel = 0.0f; return; }
    if (s_suspended) {                               /* special camera */
        s_yaw_vel = s_pitch_vel = 0.0f; s_idle_s = 0.0f;
        if (s_free_aim && s_aiming && !s_aim_stick && gui_on()) {   /* free aim: mouse and right stick turn the aim */
            extern void gui_mouse_look(float *yaw, float *pitch);
            float myaw = 0.0f, mpitch = 0.0f, rx = 0.0f, ry = 0.0f;
            gui_mouse_look(&myaw, &mpitch);
            gui_rstick(&rx, &ry);
            if (g_script_rx != 0.0f) rx = g_script_rx;
            if (s_inv_x) { myaw = -myaw; rx = -rx; }
            rx *= fabsf(rx);                         /* squared response, like the camera */
            if (s_inv_y) { mpitch = -mpitch; ry = -ry; }
            ry *= fabsf(ry);
            const float dyaw = -myaw - rx * YAW_RATE * s_speed * dt, dpitch = -mpitch - ry * PITCH_RATE * s_speed_y * dt;
            /* A lock-on is only dropped by a real turn: any mouse count dropped it before, and a
             * mouse always twitches a little when L is pressed, so it seemed not to lock (#31). */
            /* It has to come at once: a drifting stick or a twitching mouse added up over a long hold.
             * And L is mostly pressed while still turning the camera after a moving enemy: that turn
             * dropped the lock in its first frame, so flying ones seemed never to lock (#31). */
            const float turn = fabsf(dyaw) + fabsf(dpitch);
            if (turn < 0.002f || s_ticks - s_l_tick > AIM_CARRY) s_aim_carry = 0;
            const int carried = s_aim_carry && locked_on();
            if (!s_aim_moved && turned_away(carried ? 0.0f : dyaw, carried ? 0.0f : dpitch, dt)) {
                s_aim_moved = 1;
                if (locked_on()) {
                    /* Go on from the enemy. The aim started level, the way her body faced: with a
                     * flying one overhead it fell to the horizon at the first turn of the mouse, and
                     * she shot straight ahead. Now, not at her next aim pose: in a reload the game
                     * lets go of the lock by itself before that. */
                    float d[2]; gun_dir(d);
                    s_aim_yaw = d[0]; s_aim_pitch = d[1]; s_aim_active = 1; s_aim_pending = 0;
                    static int n = 0;
                    if (n++ < 40) fprintf(stderr, "twinstick: free aim takes over from the lock-on (yaw %.2f, up %.2f)\n", d[0], d[1]);
                }
            }
            s_aim_yaw += dyaw;
            s_aim_pitch += dpitch;
            if (s_aim_pitch > AIM_PITCH_MAX) s_aim_pitch = AIM_PITCH_MAX;
            if (s_aim_pitch < -AIM_PITCH_MAX) s_aim_pitch = -AIM_PITCH_MAX;
            const float pi = 3.14159265f;
            while (s_aim_yaw > pi) s_aim_yaw -= 2.0f * pi;
            while (s_aim_yaw < -pi) s_aim_yaw += 2.0f * pi;
            /* Reloading (more than a second): she is still in the aim, but there is no aim pose to turn.
             * The view stood still under the mouse and then jumped all the way at once. */
            if (s_aim_active && s_aim_moved && aya_live() && !aim_flag() && MEM_R8(s_aya + 0x1621u) == 1) aim_latch();
        }
        return;
    }
    float rx = 0.0f, ry = 0.0f;
    int m_mouse = 0;                       /* the mouse moved the camera this tick */
    if (gui_on()) gui_rstick(&rx, &ry);
    if (g_script_rx != 0.0f || g_script_ry != 0.0f) { rx = g_script_rx; ry = g_script_ry; }
    /* squared radial response: direction kept, magnitude m becomes m*m */
    const float m = sqrtf(rx * rx + ry * ry);
    if (m > 1.0f) { rx /= m; ry /= m; }
    else          { rx *= m; ry *= m; }
    if (s_inv_x) rx = -rx;
    if (s_inv_y) ry = -ry;
    /* scripted and turbo runs (real time meaningless there) step one pad read at 30 Hz */
    static int turbo = -1;
    if (turbo < 0) turbo = getenv("SR_NOVBPACE") ? 1 : 0;
    const float step = (turbo || g_script_rx != 0.0f || g_script_ry != 0.0f) ? 1.0f / 30.0f : dt;
    /* ease the turn speed toward the stick so 30 Hz pad reads don't step visibly */
    const float k = step > 0.0f ? 1.0f - expf(-step / SMOOTH_S) : 1.0f;
    s_yaw_vel   += (-rx * YAW_RATE * s_speed - s_yaw_vel) * k;
    s_pitch_vel += ( ry * PITCH_RATE * s_speed_y - s_pitch_vel) * k;   /* stick up = look up (eye lower) */
    if (fabsf(rx) < 1e-4f && fabsf(s_yaw_vel) < 0.01f) s_yaw_vel = 0.0f;
    if (fabsf(ry) < 1e-4f && fabsf(s_pitch_vel) < 0.01f) s_pitch_vel = 0.0f;
    {   /* mouse camera: motion turns the camera directly (1:1, no speed curve) */
        extern void gui_mouse_look(float *yaw, float *pitch);
        float myaw = 0.0f, mpitch = 0.0f;
        if (gui_on()) gui_mouse_look(&myaw, &mpitch);
        if (s_inv_x) myaw = -myaw;
        if (myaw != 0.0f || mpitch != 0.0f) {
            if (s_style) {
                s_abs_yaw -= myaw;
                s_abs_elev += mpitch;
            } else {
                s_yaw_off -= myaw;
                s_pitch_off += mpitch;
                if (s_pitch_off > ELEV_MAX - ELEV_MIN) s_pitch_off = ELEV_MAX - ELEV_MIN;
                if (s_pitch_off < ELEV_MIN - ELEV_MAX) s_pitch_off = ELEV_MIN - ELEV_MAX;
            }
            s_idle_s = 0.0f; m_mouse = 1;
        }
    }
    if (s_style) {   /* modern: the stick turns the absolute direction; no automatic recentre */
        s_abs_yaw += s_yaw_vel * step;
        s_abs_elev += s_pitch_vel * step;
        const float pi = 3.14159265f;
        while (s_abs_yaw > pi) s_abs_yaw -= 2.0f * pi;
        while (s_abs_yaw < -pi) s_abs_yaw += 2.0f * pi;
        if (s_abs_elev < ELEV_MIN) s_abs_elev = ELEV_MIN;
        if (s_abs_elev > ELEV_MAX) s_abs_elev = ELEV_MAX;
        if (gui_on() && gui_cam_reset()) {           /* R3 / O: behind Aya again */
            s_abs_valid = 0;
            fprintf(stderr, "twinstick: camera reset\n");
        }
        return;
    }
    if (s_yaw_vel != 0.0f) {
        s_yaw_off += s_yaw_vel * step;
        const float pi = 3.14159265f;
        while (s_yaw_off > pi) s_yaw_off -= 2.0f * pi;
        while (s_yaw_off < -pi) s_yaw_off += 2.0f * pi;
    }
    if (s_pitch_vel != 0.0f) {
        s_pitch_off += s_pitch_vel * step;
        if (s_pitch_off > ELEV_MAX - ELEV_MIN) s_pitch_off = ELEV_MAX - ELEV_MIN;
        if (s_pitch_off < ELEV_MIN - ELEV_MAX) s_pitch_off = ELEV_MIN - ELEV_MAX;
    }
    /* Recentre: once the right stick has been left alone, ease the offset back to zero so the
     * game's own follow camera (which keeps itself behind Aya) takes over again. Walking starts
     * it after recenter_delay; otherwise after recenter_delay_still, because Liberation mode
     * dashes and attacks move Aya without the left stick. R3 / O snaps back at once. */
    if (m > 0.0f || m_mouse) s_idle_s = 0.0f;
    else          s_idle_s += step;
    if (gui_on() && gui_cam_reset()) {
        s_snap = 1;
        fprintf(stderr, "twinstick: camera reset\n");
    }
    static int recentring = 0;
    const int due = s_snap || (s_recenter && s_idle_s >= (s_moving ? s_recenter_delay : s_recenter_delay_still));
    if (due && (s_yaw_off != 0.0f || s_pitch_off != 0.0f)) {
        if (!recentring) fprintf(stderr, "twinstick: recentring from yaw %.2f pitch %.2f\n", s_yaw_off, s_pitch_off);
        recentring = 1;
        const float kr = 1.0f - expf(-step / (s_snap ? SNAP_TC : RECENTER_TC));
        s_yaw_off   -= s_yaw_off * kr;
        s_pitch_off -= s_pitch_off * kr;
        if (fabsf(s_yaw_off) < 0.005f)   s_yaw_off = 0.0f;
        if (fabsf(s_pitch_off) < 0.005f) s_pitch_off = 0.0f;
        if (s_yaw_off == 0.0f && s_pitch_off == 0.0f) {
            fprintf(stderr, "twinstick: recentred\n");
            recentring = 0; s_snap = 0;
        }
    } else {
        recentring = 0;
        if (s_yaw_off == 0.0f && s_pitch_off == 0.0f) s_snap = 0;
    }
    if (m > 0.0f) s_snap = 0;                        /* the stick takes over again */
}

/* End of a free aim (L released, or this aim went back to the stick). The game builds Aya's
 * matrix from her facing only while aiming, so this also runs from the pad filter. The latched
 * direction is levelled again: the follow camera tilts with it. */
static void aim_release(void) {
    if (!s_aim_active) return;
    s_aim_active = 0;
    fprintf(stderr, "twinstick: free aim released (Aya faces %.2f)\n", s_aim_yaw);
    if (!s_aya) return;
    for (uint32_t o = 0x13a0; o <= 0x13b0; o += 0x10) { wrf(s_aya + o, sinf(s_aim_yaw)); wrf(s_aya + o + 4, 0.0f); wrf(s_aya + o + 8, cosf(s_aim_yaw)); }
}

/* While L is held without a target the game looks for one every frame (0x08992DB8). Free aim dropped
 * the lock each frame and the game had it back in the next: Aya's body turned with the stick, but the
 * aim point and the aim camera stayed on the enemy, she fired past everything, and after half a
 * second aim_check took the aim for a scope and gave it back to the stick (#31, any enemy around).
 * The game only takes enemies less than this angle above or below her (80 degrees); while the player
 * aims by hand the angle is next to nothing, so it finds none. */
#define LOCK_ELEV_ADDR 0x08C337F4u
#define LOCK_ELEV      1.39626336f
static void lock_search(int on) {
    const float v = rdf(LOCK_ELEV_ADDR);
    if (on ? v == 1e-6f : fabsf(v - LOCK_ELEV) < 1e-4f) wrf(LOCK_ELEV_ADDR, on ? LOCK_ELEV : 1e-6f);
}

/* Which enemy L locks on to. The game gives points for being near its camera and for being close to
 * where that looks, and takes the best one, also behind the camera. On the PSP the camera sits behind
 * Aya; with one the player turned, a monster at its back often beat the one on screen, and the view
 * swung round to it, up to 160 degrees (#31). With a turned camera, when the game's choice is off the
 * screen, the best one on screen is taken, or else the best one just off it. It goes in the field where
 * the game looks for a prescribed target first (0x0898C2CC, -1 = none), from the press until it has
 * locked on. Nothing near the view: the game's choice stays. SR_LOCKVIEW=0: always. */
#define TARGETS_PTR   0x08C3C64Cu   /* the enemies: a std::map (id -> position, flags) at +0xF8 */
#define TARGET_FORCED (0x340u + 0x9BF8u)
#define TARGET_TIERS  0x08C2C160u   /* rows of distance, angle, points */
#define TARGET_RANGE  0xB2ACu       /* how far she can lock on, 1 = 5000 (0x08AB6374) */
#define TARGET_WEIGHT 0x08C3C5ACu   /* -> object, +0xC74: the angle's share of the points */
#define LOCK_VIEW_ANG 0.6f          /* about the half width of the picture (radians) */
#define LOCK_NEAR_ANG 1.2f          /* just off it */
#define LOCK_VIEW_LEN 2000.0f       /* the last distance tier: no points for anything further away */
#define LOCK_KEEP_LEN 3000.0f       /* the game locks on this far (seen up to 3400) */
static int s_l_turned = 0;                           /* the camera was turned when L was pressed */
static int in_ram(uint32_t a) { return a >= 0x08800000u && a < 0x0A000000u - 0x1000u && !(a & 3u); }
typedef struct { float eye[3], dir[3], flat[2], w, elev, range, pts[3], len, ang; uint32_t id[3]; int n; } LockScan;   /* best of: all, on screen, just off it */
static void lock_scan(uint32_t node, LockScan *k, int depth) {
    if (!in_ram(node) || depth > 24 || k->n++ > 200) return;
    const uint32_t id = MEM_R32(node + 0x10u), p = node + 0x14u, flags = MEM_R32(node + 0x18u), pos = MEM_R32(p);
    int ok = (flags & 9u) == 1u && in_ram(pos);
    const uint32_t head = MEM_R32(s_aya + 0xF28u);   /* the ones the game leaves out (a list) */
    if (ok && in_ram(head)) {
        uint32_t e = MEM_R32(head);
        for (int i = 0; i < 32 && e != head && in_ram(e); i++, e = MEM_R32(e)) if (MEM_R32(e + 8u) == id) ok = 0;
    }
    if (ok) {                                        /* too far away, above or below her */
        const float x = rdf(pos) - rdf(s_aya + 0x50u), y = rdf(pos + 4) - rdf(s_aya + 0x54u), z = rdf(pos + 8) - rdf(s_aya + 0x58u);
        ok = fabsf(atan2f(y, sqrtf(x * x + z * z))) < k->elev && x * x + y * y + z * z <= k->range * k->range;
    }
    if (ok) {
        const float x = rdf(pos) - k->eye[0], y = rdf(pos + 4) - k->eye[1], z = rdf(pos + 8) - k->eye[2], len = sqrtf(x * x + y * y + z * z);
        const float c = len > 1.0f ? (x * k->dir[0] + y * k->dir[1] + z * k->dir[2]) / len : 1.0f;
        const float ang = acosf(c > 1.0f ? 1.0f : c < -1.0f ? -1.0f : c);
        /* the points go by the camera's direction without its tilt (0x08B20E90) */
        const float f = len > 1.0f ? (x * k->flat[0] + z * k->flat[1]) / len : 1.0f, off = acosf(f > 1.0f ? 1.0f : f < -1.0f ? -1.0f : f);
        float pts = 0.0f;
        for (int i = 0; i < 4; i++) {
            const uint32_t t = TARGET_TIERS + 12u * i;
            const float d0 = rdf(t), a0 = rdf(t + 4), m = rdf(t + 8), d1 = rdf(t + 12), a1 = rdf(t + 16);
            if (len >= d0 && len < d1) pts += m * (1.0f - k->w) * (1.0f - (len - d0) / (d1 - d0));
            if (off >= a0 && off < a1) pts += m * k->w * (1.0f - (off - a0) / (a1 - a0));
        }
        if (pts > k->pts[0]) { k->pts[0] = pts; k->id[0] = id; k->len = len; k->ang = ang; }
        const int in = ang <= LOCK_VIEW_ANG ? 1 : ang <= LOCK_NEAR_ANG ? 2 : 0;
        if (in && len < LOCK_VIEW_LEN && pts > k->pts[in]) { k->pts[in] = pts; k->id[in] = id; }
    }
    lock_scan(MEM_R32(node + 8u), k, depth + 1); lock_scan(MEM_R32(node + 12u), k, depth + 1);
}
static uint32_t lock_pick(uint32_t mgr) {            /* -1: leave it to the game */
    const uint32_t cam = MEM_R32(s_aya + 0x168Cu), map = MEM_R32(mgr + 0xF8u), wt = MEM_R32(TARGET_WEIGHT);
    if (!in_ram(cam) || !in_ram(map) || !in_ram(wt)) return 0xFFFFFFFFu;
    LockScan k = { .w = rdf(wt + 0xC74u), .elev = rdf(LOCK_ELEV_ADDR), .range = 5000.0f * rdf(mgr + TARGET_RANGE), .pts = { -1.0f, -1.0f, -1.0f } };
    float n = 0.0f;
    for (int i = 0; i < 3; i++) { k.eye[i] = rdf(cam + 0x10u + 4 * i); k.dir[i] = rdf(cam + 0x20u + 4 * i) - k.eye[i]; n += k.dir[i] * k.dir[i]; }
    n = sqrtf(n);
    if (!(n > 1.0f && n < 1e5f && k.w >= 0.0f && k.w <= 1.0f)) return 0xFFFFFFFFu;
    for (int i = 0; i < 3; i++) k.dir[i] /= n;
    const float h = sqrtf(k.dir[0] * k.dir[0] + k.dir[2] * k.dir[2]);
    if (h < 0.1f) return 0xFFFFFFFFu;
    k.flat[0] = k.dir[0] / h; k.flat[1] = k.dir[2] / h;
    lock_scan(MEM_R32(map + 4u), &k, 0);
    if (k.pts[0] < 0.0f) return 0xFFFFFFFFu;
    if (k.ang > LOCK_VIEW_ANG) {
        if (k.pts[1] >= 0.0f) return k.id[1];
        if (k.pts[2] >= 0.0f) return k.id[2];
        return 0xFFFFFFFFu;
    }
    /* on screen already: that one, because a frame later the points may favour another */
    return k.len < LOCK_KEEP_LEN ? k.id[0] : 0xFFFFFFFFu;
}
static void lock_in_view(int on) {
    static uint32_t ours = 0xFFFFFFFFu;              /* what we put there */
    static int use = -1; if (use < 0) { const char *e = getenv("SR_LOCKVIEW"); use = !(e && e[0] == '0'); }
    const uint32_t mgr = MEM_R32(TARGETS_PTR);
    if (!use || !in_ram(mgr) || !in_ram(mgr + TARGET_RANGE)) return;
    const uint32_t field = mgr + TARGET_FORCED, was = MEM_R32(field);
    if (was != 0xFFFFFFFFu && was != ours) return;   /* the game's own */
    const uint32_t want = on && s_l_turned && aya_live() && !locked_on() ? lock_pick(mgr) : 0xFFFFFFFFu;
    if (want != was) MEM_W32(field, want);
    ours = want;
}

/* Aim along the camera: L aims wherever Aya faces, and turning the camera doesn't turn her.
 * When L is pressed with the camera turned (and the left stick idle), hold L back for a few
 * samples and feed "left stick forward" instead: the game's own camera-relative movement turns
 * Aya to face where the camera looks, then L goes through and she aims that way. Runs on every
 * pad sample (60 Hz), before the game sees it. SR_TWINSTICK_AIMTURN=0 disables it. */
/* Full analog running direction (issue #15, Esc menu "Left stick"). The game keeps Aya on her
 * heading while the stick points within about 35 degrees of it (the same on PPSSPP: 10, 20 and
 * 30 degrees all run straight), so small corrections did nothing and the stick felt like a d-pad.
 * Inside that band her heading is turned towards the stick's direction here, through her root
 * matrix (Aya +0x20 right, +0x40 forward rows), which the game reads her heading back from;
 * outside it the game turns her itself as before. */
#define AM_BAND 0.70f      /* radians: the game's own band ends between 38 and 39 degrees; with 0.65 (37.2) a
                            * turn of 38 fell between the two and did nothing */
#define AM_STEP 0.09f      /* radians per pad sample (60 Hz) */
static void analog_move(uint32_t btn, uint8_t lx, uint8_t ly) {
    if (!s_analog_move || !aya_live() || !s_view_look_ok || s_suspended || s_aiming) return;
    if (btn & 0xF300u) return;                         /* L, R, face buttons: dodges, attacks */
    if (s_ticks - s_hook_tick > 4) return;             /* the gameplay camera is running */
    const float dx = (float)lx - 128.0f, dy = (float)ly - 128.0f;
    if (dx * dx + dy * dy < 40.0f * 40.0f) return;
    if (fabsf(rdf(s_aya + 0x24)) > 0.01f || fabsf(rdf(s_aya + 0x44)) > 0.01f) return;   /* upright only */
    static float sign = 0.0f;
    if (sign == 0.0f) { const char *e = getenv("SR_AMSIGN"); sign = e ? (float)atof(e) : -1.0f; }
    const float want = s_view_look + sign * atan2f(dx, -dy);   /* the game runs straight along s_view_look */
    float h = atan2f(rdf(s_aya + 0x40), rdf(s_aya + 0x48));
    float d = want - h;
    while (d > 3.14159265f) d -= 6.2831853f;
    while (d < -3.14159265f) d += 6.2831853f;
    if (fabsf(d) < 0.004f || fabsf(d) > AM_BAND) return;
    h += d > AM_STEP ? AM_STEP : d < -AM_STEP ? -AM_STEP : d;
    const float c = cosf(h), sn = sinf(h);
    wrf(s_aya + 0x20, c);  wrf(s_aya + 0x28, -sn);
    wrf(s_aya + 0x40, sn); wrf(s_aya + 0x48, c);
}

/* Turn Aya to face where the camera looks, in place, through her root matrix (as analog_move
 * does). Returns 0 when she can't be turned that way (not on her feet, no camera). */
static int face_camera(void) {
    if (!aya_live() || !s_view_look_ok || s_suspended) return 0;
    if (fabsf(rdf(s_aya + 0x24)) > 0.01f || fabsf(rdf(s_aya + 0x44)) > 0.01f) return 0;   /* upright only */
    const float c = cosf(s_view_look), sn = sinf(s_view_look);
    wrf(s_aya + 0x20, c);  wrf(s_aya + 0x28, -sn);
    wrf(s_aya + 0x40, sn); wrf(s_aya + 0x48, c);
    return 1;
}

#define AIM_TURN_SAMPLES 10
#define AIM_FACE_SAMPLES 4   /* L waits two game frames while she is turned in place */
void sr_twinstick_filter(uint32_t *btn, uint8_t *lx, uint8_t *ly) {
    static int on = -1, phase = 0, prev_l = 0, in_place = 0;
    init_once();
    if (on < 0) { const char *e = getenv("SR_TWINSTICK_AIMTURN"); on = s_on && !(e && e[0] == '0'); }
    s_moving = abs((int)*lx - 128) >= 40 || abs((int)*ly - 128) >= 40;   /* recentre input */
    {   /* SR_FACELOG=1: the stick and Aya's facing, twice a second (movement checks) */
        static int fl = -1; if (fl < 0) fl = getenv("SR_FACELOG") ? 1 : 0;
        if (fl && s_aya && (s_ticks % 30) == 0)
            fprintf(stderr, "face: stick %d,%d (angle %.2f) facing %.3f\n", *lx - 128, *ly - 128,
                    atan2f((float)(*lx - 128), (float)(128 - *ly)), rdf(s_aya + 0x4c4));
    }
    if (!on) return;
    const int l = (*btn & 0x0100u) != 0;
    const int stick_idle = abs((int)*lx - 128) < 40 && abs((int)*ly - 128) < 40;
    if (s_free_aim) {                  /* free aim turns Aya itself, from the first frame of aiming */
        if (l && !prev_l && s_view_look_ok && s_ticks - s_hook_tick <= 4) { s_aim_look = s_view_look; s_aim_pending = 1; }
        if (!l) { aim_release(); s_aim_pending = s_aim_moved = s_aim_stick = 0; turn_reset(); }
    } else if (l && !prev_l && stick_idle && !s_noaim_area && fabsf(s_yaw_off) > 0.2f && s_ticks - s_hook_tick <= 4) {
        /* Turned in place: feeding "stick forward" made her take a step before aiming, on nearly
         * every L press with the modern camera, which is rarely right behind her (#31). The old
         * way stays for when she can't be turned directly (SR_AIMFACE=0 forces it). */
        static int ip = -1; if (ip < 0) { const char *e = getenv("SR_AIMFACE"); ip = !(e && e[0] == '0'); }
        in_place = ip && face_camera();
        phase = in_place ? AIM_FACE_SAMPLES : AIM_TURN_SAMPLES;
        fprintf(stderr, "twinstick: aim along the camera (turning Aya %.2f rad first%s)\n", s_yaw_off, in_place ? ", in place" : "");
    }
    prev_l = l;
    if (!l) phase = 0;
    if (phase > 0) {
        phase--;
        *btn &= ~0x0100u;          /* L waits */
        if (in_place) face_camera();   /* again each sample: the game may rebuild her matrix once more */
        else { *lx = 128; *ly = 0; }   /* stick forward: face the camera's direction */
    }
    analog_move(*btn, *lx, *ly);
    {   /* SR_MOVELOG: the stick the game gets, Aya's heading and position, every pad sample */
        static int ml = -1; if (ml < 0) ml = getenv("SR_MOVELOG") ? 1 : 0;
        if (ml && aya_live())
            fprintf(stderr, "movelog: tick %u stick %d %d btn %04x head %.3f pos %.1f %.1f look %.3f\n", s_ticks, *lx, *ly, *btn & 0xFFFFu,
                    atan2f(rdf(s_aya + 0x40), rdf(s_aya + 0x48)), rdf(s_aya + 0x50), rdf(s_aya + 0x58), s_view_look);
    }
    /* Aim with the right stick: while L reaches the game, the PSP's single analog stick moves
     * the aim with the weapons whose aim the game moves itself (sniper scope, grenade / egg
     * launcher; with the others it strafes). Without free aim, or when free aim found that the
     * game doesn't follow it (aim_stick), the right stick and the mouse are fed to it. Not while the
     * left stick is pushed: replacing it stopped Aya in the middle of a strafe, for as long as the
     * right stick was held (#31, #15). A vehicle's gun is aimed with the stick all the time. */
    const int gunner = s_gun_tick && s_ticks - s_gun_tick <= 4;
    if (gui_on() && stick_idle && (gunner || ((*btn & 0x0100u) && (!s_free_aim || s_aim_stick) && aim_flag()))) {
        float rx = 0.0f, ry = 0.0f;
        gui_rstick(&rx, &ry);
        if (s_inv_x) rx = -rx;
        if (s_inv_y) ry = -ry;
        if ((s_style || s_aim_stick || gunner) && rx * rx + ry * ry <= 0.0004f) {   /* the mouse moves the aim */
            /* Mouse motion becomes stick deflection that fades over ~0.1 s: the game reads the
             * pad once per frame (30 Hz) and keeps the latest sample, so a one-sample spike
             * could be missed; steady motion settles at 4x the per-sample amount. */
            static float ax_f = 0.0f, ay_f = 0.0f;
            extern void gui_mouse_look(float *yaw, float *pitch);
            float my = 0.0f, mp = 0.0f;
            gui_mouse_look(&my, &mp);
            if (s_inv_x) my = -my;
            ax_f = fmaxf(-1.0f, fminf(1.0f, ax_f * 0.75f + my * MODERN_AIM_GAIN));
            ay_f = fmaxf(-1.0f, fminf(1.0f, ay_f * 0.75f + mp * MODERN_AIM_GAIN));
            if (fabsf(ax_f) < 0.02f) ax_f = 0.0f;
            if (fabsf(ay_f) < 0.02f) ay_f = 0.0f;
            /* past the game's dead zone: any motion starts at 0.35 of a full push */
            rx = ax_f == 0.0f ? 0.0f : copysignf(0.35f + 0.65f * fabsf(ax_f), ax_f);
            ry = ay_f == 0.0f ? 0.0f : copysignf(0.35f + 0.65f * fabsf(ay_f), ay_f);
            static int nlog = 0;
            if ((rx != 0.0f || ry != 0.0f) && nlog < 20) { nlog++; fprintf(stderr, "twinstick: mouse aim %.2f %.2f\n", rx, ry); }
        }
        if (rx * rx + ry * ry > 0.0004f) {
            int ax = 128 + (int)lrintf(rx * 127.0f), ay = 128 + (int)lrintf(ry * 127.0f);
            *lx = (uint8_t)(ax < 0 ? 0 : ax > 255 ? 255 : ax);
            *ly = (uint8_t)(ay < 0 ? 0 : ay > 255 ? 255 : ay);
        }
    }
    /* What the game sees: L (aim, including the egg launcher) or Triangle (Overdive view)
     * switch to the game's own special cameras, which the orbit must leave alone. */
    /* Triangle counts once it has been held alone for a moment: Triangle + Circle with the
     * Overdive bar not full is a quick stun move (it cancels a dodge's recovery) with no special
     * camera, and treating it as one reset the orbit with a jump (issue #23). The Overdive
     * view itself also shows up by its field of view (update_special). */
    {
        static int tri_n = 0;
        tri_n = (*btn & 0x1000u) && !(*btn & 0x2000u) ? tri_n + 1 : 0;
        /* L: only once the game builds Aya's aim pose (hook mat_from_yaw). Where she can't aim
         * (the Overdive Room) L changes nothing, and taking it as the aim camera reset the
         * orbit with a jump (issue #26). */
        const int aim_pose = s_pose_tick && s_ticks - s_pose_tick <= 8;
        /* Where she can't aim (safe rooms, the Overdive Room) the game turns its camera behind Aya
         * while L is held and moves her by that camera. No aim pose a few reads after the press:
         * hand the view to the game's camera too (eased in, update_special), and stop turning her
         * to our view for an aim that never starts (issue #26: she snapped to the camera's way). */
        if ((*btn & 0x0100u) && !s_aiming) {          /* pressed; known no-aim place: at once */
            s_l_tick = s_ticks; s_l_noaim = s_noaim_area; s_latched = 0; s_aim_carry = 1; s_aim_cam = 0;
            s_l_turned = s_style || fabsf(s_yaw_off) > 0.2f;   /* modern and centred: always their own direction */
            { extern void ge_skin_watch(int); ge_skin_watch(20); }
            if (s_noaim_area) s_aim_pending = 0;
            s_press_face_ok = aya_live();
            if (s_press_face_ok) {
                static const uint16_t o[7] = { 0x4c4, 0x20, 0x24, 0x28, 0x40, 0x44, 0x48 };
                for (int i = 0; i < 7; i++) s_press_face[i] = rdf(s_aya + o[i]);
            }
        }
        if (!(*btn & 0x0100u)) s_l_noaim = 0;
        else if ((s_pose_tick && s_pose_tick - s_l_tick < 0x80000000u) || aim_flag() || locked_on() || s_aim_cam) {   /* aiming works */
            /* The flag or a lock-on counts too: with an enemy to the side Aya turns to it first, and
             * while she is being hit she can't pose at all; that was taken for a place without
             * aiming. The camera then went behind her in the middle of the aim, and jumped again at
             * every L after that (#31). The aim camera counts as well: while she gets up from a dodge
             * roll it is on, but the flag isn't yet, and the next L then swung round to her back. */
            if (s_l_noaim) { s_l_noaim = 0; s_in_on = 0; }
            s_noaim_area = 0;
        }
        else if (!s_l_noaim && s_ticks - s_l_tick >= NOAIM_TICKS) {
            s_l_noaim = 1; s_aim_pending = 0;
            if (s_ticks - s_hook_tick <= 4) s_noaim_area = 1;   /* not from a movie or menu */
            if (s_latched && s_press_face_ok && !s_moving && aya_live()) {   /* the latch turned her: back */
                static const uint16_t o[7] = { 0x4c4, 0x20, 0x24, 0x28, 0x40, 0x44, 0x48 };
                for (int i = 0; i < 7; i++) wrf(s_aya + o[i], s_press_face[i]);
            }
            static int n = 0;
            if (n++ < 40) fprintf(stderr, "twinstick: L where Aya can't aim: the game's camera behind her\n");
        }
        /* The aim flag comes one read before the pose, and that read the game's camera already
         * jumps its target far ahead (its aim camera): taken as a cut, our view was rebuilt around
         * that target with the eye in front of Aya, and the aim view eased in from there, a third
         * of a second without her on screen (#22's clip, #31's "dive camera" flash, walking). */
        s_btn_special = ((*btn & 0x0100u) && (aim_pose || aim_flag() || s_l_noaim)) || tri_n >= 8;
        static int al = -1; if (al < 0) al = getenv("SR_AIMLOG") ? 1 : 0;
        if (al && (*btn & 0x0100u) && ((s_ticks % 10) == 0 || s_ticks - s_l_tick < 12))
            fprintf(stderr, "aimlog: tick %u (+%u) pose age %u aya age %u flag %x/%.1f special %d moving %d aim_stick %d\n", s_ticks,
                    s_ticks - s_l_tick, s_pose_tick ? s_ticks - s_pose_tick : 9999u, s_aya_tick ? s_ticks - s_aya_tick : 9999u,
                    s_aya ? MEM_R32(s_aya + 0x1580u) : 0xFFu, s_aya ? rdf(s_aya + 0x390u) : -1.0f,
                    s_btn_special, s_moving, s_aim_stick);
    }
    if (s_aiming && !(*btn & 0x0100u)) s_rel_tick = s_ticks;
    s_aiming = (*btn & 0x0100u) != 0;
    const int by_hand = s_free_aim && s_aiming && s_aim_moved && !s_aim_stick;
    lock_search(!by_hand);
    lock_in_view(s_aiming && !by_hand && s_ticks - s_l_tick < 30);
}

/* Rotate the eye of the camera object at base (eye +0x10, target +0x20) around its target by
 * the current offset, unless the eye is still the one we wrote last time. */
/* Modern style: the view camera's target we shifted, in case the game doesn't rewrite it every
 * frame like the eye (then the shift is taken off before it is applied again). */
static uint32_t s_tgt_obj; static float s_tgt_written[3], s_tgt_orig[3];
static int s_own = 0;                                /* Aya is dead: the game gets its own view back each frame (own_view) */
static float s_eye_orig[3];                          /* ... its eye, before ours went in */
/* Modern / centred: when a special camera (aim, Overdive) ends, the view eases from where that
 * camera looked to the follow view over BLEND_S instead of jumping (issue #12). */
#define BLEND_S 0.35
static int s_blend_on = 0; static double s_blend_t0;
static float s_bl_eye[3], s_bl_tgt[3], s_sp_eye[3], s_sp_tgt[3];
static int s_sp_ok = 0, s_sp_aim = 0;                /* s_sp_aim: it was the aim camera */
static unsigned s_sp_tick = 0;                       /* pad read when it came on */
static float s_fv_eye[3], s_fv_tgt[3];               /* the follow view last shown (all styles) */
static int s_fv_ok = 0;
static double s_in_t0;                               /* easing into the game's camera (L, no aim) */
static float s_in_eye[3], s_in_tgt[3];
static int s_soft = 0;                               /* the special camera is the L-no-aim one */
static float s_view_eye[3], s_view_tgt[3];           /* the last follow view we showed */
static int s_view_ok = 0;

/* Walls (issue #11 "seeing through walls"). The game keeps its follow camera out of walls by
 * sweeping the line from Aya to the camera (cam_collide, called from the follow camera at
 * 0x08AC1544 with a1 = start point, a2 = offset to the eye) and shortening the distance where it
 * hits. Our modern / centred camera looks along another line (its own direction, over the
 * shoulder), so the game's sweep missed the walls ours ran into. The sweep is given our line
 * instead; how far the game then lets its eye go (s_col_*) shortens our camera the same way. */
#define COLLIDE_RA 0x08AC1548u
#define WALL_IN_TC  0.05f     /* seconds: towards Aya when a wall gets in the way */
#define WALL_OUT_TC 0.20f     /* and back out once it is gone */
static float s_col_start[3], s_col_len = 0.0f, s_col_nominal = 0.0f;
static unsigned s_col_tick = 0;

static float fov_standard(void);
static void cam_collide(CpuState *s) {
    if (!s_style || !s_abs_valid || s_suspended || s->r[31] != COLLIDE_RA) return;
    const uint32_t pa = s->r[5], va = s->r[6];
    if (pa < 0x08800000u || pa >= 0x0A000000u - 16u || va < 0x08800000u || va >= 0x0A000000u - 16u) return;
    float p[3] = { rdf(pa), rdf(pa + 4), rdf(pa + 8) };
    const float v[3] = { rdf(va), rdf(va + 4), rdf(va + 8) };
    const float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!(len > 1.0f && len < 100000.0f)) return;
    const float yaw = s_abs_yaw, elev = s_abs_elev;
    float want = len, side = 0.0f;
    if (s_style == 1) {                              /* the same framing as rotate_camera */
        side = MODERN_SIDE * len;
        want = len * MODERN_DOLLY;
        p[1] += MODERN_RAISE * want;
    }
    /* From Aya out to where our eye goes, over the shoulder: the line started at the shoulder before,
     * and with a wall right beside her that point was in the wall already. The sweep then met nothing,
     * and the camera stood outside the level and looked past it. */
    const float ch = cosf(elev) * want;
    const float o[3] = { sinf(yaw) * ch + cosf(yaw) * side, sinf(elev) * want, cosf(yaw) * ch - sinf(yaw) * side };
    wrf(pa, p[0]); wrf(pa + 4, p[1]); wrf(pa + 8, p[2]);
    for (int i = 0; i < 3; i++) wrf(va + 4 * i, o[i]);
    /* The room it keeps (30 units) suits the missions' narrow view. The HQ's is wider: looking along a
     * wall, its corner reached into it. */
    const float fov = fov_standard();
    if (fov > 0.7f && fov < 1.5f && s->f[12] > 0.0f) s->f[12] *= fminf(1.4f, tanf(0.5f * fov) / 0.364f * 1.08f);
    memcpy(s_col_start, p, sizeof(p));
    s_col_len = sqrtf(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]); s_col_nominal = len;
    s_col_tick = s_ticks;
}

static void rotate_camera(uint32_t base, const char *why) {
    const int view = why[0] == 'v';                  /* the view camera's source (else the logic camera) */
    if (!s_style && s_yaw_off == 0.0f && s_pitch_off == 0.0f) return;
    if (base < 0x08800000u || base >= 0x0A000000u - 0x40u) return;
    int slot = -1, freeslot = -1;
    for (int i = 0; i < MAX_CAMS; i++) {
        if (s_last[i].base == base) { slot = i; break; }
        if (!s_last[i].base && freeslot < 0) freeslot = i;
    }
    const uint32_t eye = base + 0x10u, tgt = base + 0x20u;
    float e[3] = { rdf(eye), rdf(eye + 4), rdf(eye + 8) };
    if (slot >= 0 && memcmp(e, s_last[slot].eye, sizeof(e)) == 0) return;   /* already done */
    if (slot < 0) {
        slot = freeslot >= 0 ? freeslot : 0;
        s_last[slot].base = base;
        fprintf(stderr, "twinstick: rotating camera object 0x%08x (%s)\n", base, why);
    }
    float t[3] = { rdf(tgt), rdf(tgt + 4), rdf(tgt + 8) };
    if (s_style && view && base == s_tgt_obj && memcmp(t, s_tgt_written, sizeof(t)) == 0)
        memcpy(t, s_tgt_orig, sizeof(t));            /* our shifted target from last frame: undo */
    const float v[3] = { e[0] - t[0], e[1] - t[1], e[2] - t[2] };
    const float horiz = sqrtf(v[0] * v[0] + v[2] * v[2]);
    float dist = sqrtf(horiz * horiz + v[1] * v[1]);
    if (!(dist > 1.0f && dist < 100000.0f)) return;
    const float game_yaw = atan2f(v[0], v[2]), game_elev = atan2f(v[1], horiz);
    float yaw, elev;
    if (s_style && !view && !s_abs_valid) return;    /* modern: the view camera sets the direction first */
    if (s_style) {                                   /* modern: an absolute direction */
        if (!s_abs_valid) {
            s_abs_yaw = game_yaw; s_abs_elev = game_elev; s_abs_valid = 1;
            fprintf(stderr, "twinstick: modern camera direction from the game (yaw %.2f, elevation %.2f)\n", game_yaw, game_elev);
        }
        yaw = s_abs_yaw;
        /* the logic camera has its own tilt (steeper than the view's): it gets the same change */
        elev = view ? s_abs_elev : game_elev + s_pitch_off;
        if (view) {                                  /* what the aim turn and the menu look at */
            float d = s_abs_yaw - game_yaw;
            while (d > 3.14159265f) d -= 6.2831853f;
            while (d < -3.14159265f) d += 6.2831853f;
            s_yaw_off = d; s_pitch_off = s_abs_elev - game_elev;
        }
    } else {
        yaw = game_yaw + s_yaw_off; elev = game_elev + s_pitch_off;
    }
    if (elev < ELEV_MIN) elev = ELEV_MIN;
    if (elev > ELEV_MAX) elev = ELEV_MAX;
    /* how far the game let its eye go along our line (cam_collide): a wall shortens ours too */
    float wall = 1.0f;
    if (view && s_own) dist /= MODERN_DOLLY;         /* its eye stopped at our distance */
    else if (s_style && view && s_col_len > 1.0f && s_ticks - s_col_tick <= 4) {
        const float dx = e[0] - s_col_start[0], dy = e[1] - s_col_start[1], dz = e[2] - s_col_start[2];
        wall = sqrtf(dx * dx + dy * dy + dz * dz) / s_col_len;
        if (wall > 1.0f) wall = 1.0f;
        if (wall < 0.05f) wall = 0.05f;
        /* The sweep's answer jumps from one frame to the next at a pillar or a corner, and the whole
         * view with it: go in over a few frames, back out slower (#31). */
        static float eased = 1.0f; static double wt = 0.0;
        const double wn = now_s(); const float wdt = (float)(wn - wt); wt = wn;
        if (wdt > 0.25f || wdt < 0.0f || !s_view_ok) eased = wall;   /* first frame of this view */
        else eased += (wall - eased) * (1.0f - expf(-wdt / (wall < eased ? WALL_IN_TC : WALL_OUT_TC)));
        wall = eased;
        dist = s_col_nominal;                        /* the game's eye is on our line now: its own distance */
        { static int n = 0; static float last = 1.0f; if (getenv("SR_WALLLOG") && fabsf(wall - last) > 0.05f && n++ < 200) { last = wall; fprintf(stderr, "WALL %.2f nominal %.0f start %.0f %.0f %.0f target %.0f %.0f %.0f\n", wall, s_col_nominal, s_col_start[0], s_col_start[1], s_col_start[2], t[0], t[1], t[2]); } }
    }
    float tw[3] = { t[0], t[1], t[2] };              /* the target written back */
    if (s_style && view) { memcpy(s_tgt_orig, t, sizeof(t)); memcpy(s_eye_orig, e, sizeof(e)); }
    if (s_style == 1 && view) {                      /* over the shoulder: closer, to the side */
        float side = MODERN_SIDE * dist * wall;      /* pulled in by a wall: back towards the middle */
        /* The game lets its eye no nearer than 80 units, wall or not. With so little room stay right
         * behind her: the shift alone took the view into the wall beside her. */
        if (wall < 1.0f) side *= fmaxf(0.0f, fminf(1.0f, (wall * s_col_len - 80.0f) / 50.0f));
        dist *= MODERN_DOLLY;
        const float rx = cosf(yaw), rz = -sinf(yaw);   /* horizontal, perpendicular to the view */
        tw[0] += rx * side; tw[2] += rz * side; tw[1] += MODERN_RAISE * dist;
    }
    dist *= wall;
    const float ch = cosf(elev) * dist;
    e[0] = tw[0] + sinf(yaw) * ch;
    e[1] = tw[1] + sinf(elev) * dist;
    e[2] = tw[2] + cosf(yaw) * ch;
    /* Looking up all the way put the eye below the ground (issue #29): keep it above the floor
     * Aya stands on (her position, Aya +0x54, is at her feet). */
    if (s_aya && elev < 0.0f) {
        const float floor_y = rdf(s_aya + 0x54) + FLOOR_CLEAR;
        if (fabsf(floor_y) < 1e6f && e[1] < floor_y && tw[1] > floor_y) e[1] = floor_y;
    }
    if (s_style && view && s_blend_on) {             /* back from aiming / Overdive: ease, don't snap */
        float k = (float)((now_s() - s_blend_t0) / BLEND_S);
        if (k >= 1.0f || k < 0.0f) s_blend_on = 0;
        else {
            k = k * k * (3.0f - 2.0f * k);
            for (int i = 0; i < 3; i++) {
                e[i] = s_bl_eye[i] + (e[i] - s_bl_eye[i]) * k;
                tw[i] = s_bl_tgt[i] + (tw[i] - s_bl_tgt[i]) * k;
            }
        }
    }
    wrf(eye, e[0]); wrf(eye + 4, e[1]); wrf(eye + 8, e[2]);
    if (s_style && view) {
        wrf(tgt, tw[0]); wrf(tgt + 4, tw[1]); wrf(tgt + 8, tw[2]);
        s_tgt_obj = base; memcpy(s_tgt_written, tw, sizeof(tw));
        memcpy(s_view_eye, e, sizeof(e)); memcpy(s_view_tgt, tw, sizeof(tw)); s_view_ok = 1;
    }
    memcpy(s_last[slot].eye, e, sizeof(e));
}

/* Camera-cut detection, run on the view camera's source before it is rotated. A cut (new shot,
 * cutscene camera, respawn) shows up as a different source object or as a jump of the game's
 * own (unrotated) target or eye that no follow motion produces in one frame; the offset is
 * then dropped so the new shot starts exactly as the game frames it. */
static uint32_t s_cut_src = 0;
static int s_shown_ok = 0;                           /* the last view shown is usable (view_shown) */
static int s_ae_on = 0;                              /* the shown view is on a spring behind the real one */
static float s_cut_tgt[3], s_cut_eye[3], s_cut_aya[3];
static uint32_t s_cut_aya_obj = 0;                   /* s_cut_aya is this Aya's position */

/* A hit can put Aya 80 units further in one frame, and the game's camera with her. That is no cut:
 * dropping the player's direction for it turned the view with every such hit (#31). */
static int moved_with_aya(const float *t) {
    if (!aya_live() || s_cut_aya_obj != s_aya) return 0;
    float moved = 0.0f, off = 0.0f;
    for (int i = 0; i < 3; i++) {
        const float da = rdf(s_aya + 0x50u + 4 * i) - s_cut_aya[i], d = t[i] - s_cut_tgt[i] - da;
        moved += da * da; off += d * d;
    }
    return moved > 30.0f * 30.0f && moved < 250.0f * 250.0f && off < 50.0f * 50.0f;
}

static void reset_offset(const char *why) {
    if (s_yaw_off != 0.0f || s_pitch_off != 0.0f)
        fprintf(stderr, "twinstick: camera cut (%s), offset reset\n", why);
    s_yaw_off = s_pitch_off = 0.0f;
    s_abs_valid = 0;                                 /* modern: take the new shot's direction */
    s_own = 0;
    memset(s_last, 0, sizeof(s_last));
}

/* When Aya dies the game no longer sets its camera afresh every frame but moves it on from where it
 * is: the target over to her body in ten frames, the eye hardly at all. In the modern style that was
 * our view, over the shoulder and closer, and both were put on top of it again every frame: the view
 * slid 200 units to the side, turned up to 50 degrees in one frame when check_cut took that for a cut
 * (#31), and crept into the body. So once she is dead: take our part off again, and give the game its
 * own view back after every picture (own_restore) until the next shot or life. */
static int aya_dead(void) { return aya_live() && rdf(s_aya + 0x36cu) <= 0.0f; }
static void own_view(uint32_t src) {
    /* (five seconds after her death her object isn't run any more, but the view stays) */
    if (s_own && (s_style != 1 || src != s_tgt_obj || s_suspended || (aya_live() && !aya_dead()))) s_own = 0;
    if (s_own || s_style != 1 || src != s_tgt_obj || s_suspended || !s_view_ok || !aya_dead()) return;
    float t[3], e[3], w = 0.0f, o = 0.0f, de = 0.0f;
    for (int i = 0; i < 3; i++) {
        t[i] = rdf(src + 0x20 + 4 * i); e[i] = rdf(src + 0x10 + 4 * i);
        w += (t[i] - s_tgt_written[i]) * (t[i] - s_tgt_written[i]);
        o += (t[i] - s_tgt_orig[i]) * (t[i] - s_tgt_orig[i]);
        de += (e[i] - s_view_eye[i]) * (e[i] - s_view_eye[i]);
    }
    if (w >= o || de > 60.0f * 60.0f) return;        /* set afresh after all */
    for (int i = 0; i < 3; i++) {
        const float d = s_tgt_written[i] - s_tgt_orig[i];
        wrf(src + 0x20 + 4 * i, t[i] - d); wrf(src + 0x10 + 4 * i, e[i] - d);
    }
    s_own = 1;
}
/* Every pad read, between the picture and the game's next move of its camera. */
static void own_restore(void) {
    if (!s_own || s_suspended || s_ticks - s_hook_tick > 1) return;
    for (int i = 0; i < 3; i++)                      /* only while it is still our view that is in there */
        if (rdf(s_tgt_obj + 0x20 + 4 * i) != s_tgt_written[i] || rdf(s_tgt_obj + 0x10 + 4 * i) != s_view_eye[i]) return;
    for (int i = 0; i < 3; i++) { wrf(s_tgt_obj + 0x20 + 4 * i, s_tgt_orig[i]); wrf(s_tgt_obj + 0x10 + 4 * i, s_eye_orig[i]); }
}

static void check_cut(uint32_t src) {
    if (src < 0x08800000u || src >= 0x0A000000u - 0x40u) return;
    float e[3] = { rdf(src + 0x10), rdf(src + 0x14), rdf(src + 0x18) };
    const float t[3] = { rdf(src + 0x20), rdf(src + 0x24), rdf(src + 0x28) };
    /* Our own rotated eye from earlier this frame is not the game's: compare against the
     * last fresh one instead, which is what the game would have left there. */
    for (int i = 0; i < MAX_CAMS; i++)
        if (s_last[i].base == src && memcmp(e, s_last[i].eye, sizeof(e)) == 0) { memcpy(e, s_cut_eye, sizeof(e)); break; }
    if (!s_cut_src) reset_offset("first camera");
    else {
        const float dt = sqrtf((t[0] - s_cut_tgt[0]) * (t[0] - s_cut_tgt[0]) + (t[1] - s_cut_tgt[1]) * (t[1] - s_cut_tgt[1]) +
                               (t[2] - s_cut_tgt[2]) * (t[2] - s_cut_tgt[2]));
        const float de = sqrtf((e[0] - s_cut_eye[0]) * (e[0] - s_cut_eye[0]) + (e[1] - s_cut_eye[1]) * (e[1] - s_cut_eye[1]) +
                               (e[2] - s_cut_eye[2]) * (e[2] - s_cut_eye[2]));
        const float dist = sqrtf((e[0] - t[0]) * (e[0] - t[0]) + (e[1] - t[1]) * (e[1] - t[1]) + (e[2] - t[2]) * (e[2] - t[2]));
        if (src != s_cut_src) {
            static int n = 0;
            if (n++ < 30) fprintf(stderr, "twinstick: view camera source 0x%08x -> 0x%08x\n", s_cut_src, src);
            reset_offset("new camera source");
            s_noaim_area = 0;
            /* another room or shot: nothing to ease from (through a door with L just let go, the view
             * flew across the whole level from the old room) */
            s_sp_ok = s_blend_on = s_in_on = s_shown_ok = s_fv_ok = s_ae_on = 0;
        }
        else if (dt > fmaxf(0.3f * dist, 60.0f) && !s_suspended && moved_with_aya(t)) {
            if (s_fv_ok) {                           /* follow her there over a moment */
                memcpy(s_bl_eye, s_fv_eye, sizeof(s_bl_eye)); memcpy(s_bl_tgt, s_fv_tgt, sizeof(s_bl_tgt));
                s_blend_on = 1; s_blend_t0 = now_s();
            }
        }
        else if (dt > fmaxf(0.3f * dist, 60.0f)) reset_offset("target jump");
        /* with cam_collide the game's eye follows our turns, so only its target tells a cut */
        else if (de > fmaxf(0.5f * dist, 100.0f) && s_ticks - s_col_tick > 4) reset_offset("eye jump");
    }
    s_cut_src = src;
    memcpy(s_cut_tgt, t, sizeof(t));
    memcpy(s_cut_eye, e, sizeof(e));
    s_cut_aya_obj = aya_live() ? s_aya : 0;
    if (s_cut_aya_obj) for (int i = 0; i < 3; i++) s_cut_aya[i] = rdf(s_aya + 0x50u + 4 * i);
}

/* Special cameras. The orbit only belongs on the game's normal follow camera. Aim (L, also the
 * egg launcher), the Overdive view (Triangle), Overdive jumps and Liberation mode use the game's
 * own cameras; rotating those put the eye inside Aya or fought the game's framing. Besides the
 * buttons, a special camera shows as a field of view (camera object +0x50) different from the
 * follow camera's. The follow camera's fov is learned as the value in use the longest (a small
 * time-weighted table with slow decay), so a Liberation run of a few seconds doesn't become the
 * reference. While a special camera is live the offset is dropped and nothing is rotated, so the
 * normal camera comes back behind Aya. */
#define FOV_SLOTS 6
#define AIM_FRESH_REL 14         /* pad reads after L is let go in which the aim camera is on its way back */
static struct { float fov, w; } s_fov[FOV_SLOTS];

static float fov_standard(void) {
    int best = -1;
    for (int i = 0; i < FOV_SLOTS; i++)
        if (s_fov[i].w > 3.0f && (best < 0 || s_fov[i].w > s_fov[best].w)) best = i;
    return best >= 0 ? s_fov[best].fov : 0.0f;
}

static void fov_observe(float fov) {
    for (int i = 0; i < FOV_SLOTS; i++) s_fov[i].w *= 0.9999f;   /* ~4 min memory at 30 Hz */
    int hit = -1, low = 0;
    for (int i = 0; i < FOV_SLOTS; i++) {
        if (s_fov[i].w > 0.0f && fabsf(s_fov[i].fov - fov) <= 0.005f * fabsf(fov)) { hit = i; break; }
        if (s_fov[i].w < s_fov[low].w) low = i;
    }
    if (hit < 0) { hit = low; s_fov[hit].fov = fov; s_fov[hit].w = 0.0f; }
    s_fov[hit].w += 1.0f / 30.0f;
}

/* The game says itself which camera is on. Aya's camera object holds them all and the number of the
 * live one: 1 = the follow camera, 2 = aim, 5 / 7 = Overdive, 10 = a vehicle's gun; a change blends
 * over ten frames. The follow camera's field of view isn't the same everywhere (the HQ 48 degrees,
 * missions 40), so after a mission, a long opening scene or a load the learned value was the old one:
 * the real follow camera counted as special and the right stick did nothing until Aya was walked. */
#define CAMCTL_VTABLE   0x08C4FC38u
#define CAMCTL_LIVE     0x1B4u
#define CAMCTL_BLEND    0x1B0u
#define EVENTCAM_VTABLE 0x08C56F40u  /* the camera of scripted scenes */
#define CAM_GUNNER      10
static int cam_number(uint32_t src) { return MEM_R32(src + 4) == CAMCTL_VTABLE ? (int)MEM_R32(src + CAMCTL_LIVE) : -1; }
/* Liberation mode uses the follow camera with its own numbers, far and wide: that stays the game's. */
#define CAMCTL_PRESET   0x330u
#define PRESET_LIBERATION 3
static int follow_live(uint32_t src) {
    return cam_number(src) == 1 && MEM_R32(src + CAMCTL_BLEND) == 0 && MEM_R32(src + CAMCTL_PRESET) != PRESET_LIBERATION;
}
/* Never ours to turn: a scripted camera, or the gun of a tank or helicopter (the gun and its sight
 * stay where they are when only the view turns). After a while their field of view counted as the
 * follow camera's, or for one frame at every second of pushing the left stick, and the view jumped. */
static int never_ours(uint32_t src) { return MEM_R32(src + 4) == EVENTCAM_VTABLE || cam_number(src) == CAM_GUNNER; }

/* This is the follow camera's field of view: no need to learn it. */
static void fov_known(float fov) {
    float w = 10.0f;
    for (int i = 0; i < FOV_SLOTS; i++) { if (s_fov[i].w > w) w = s_fov[i].w; s_fov[i].w = 0.0f; }
    s_fov[0].fov = fov; s_fov[0].w = w;
}

/* Decide, once per frame on the view camera's source, whether a special camera is live. */
static void update_special(uint32_t src) {
    float fov = rdf(src + 0x50);
    const int fov_ok = fov > 0.05f && fov < 4.0f;
    /* A hit takes the aim away for up to three seconds (no pose, no flag) with L still held and the aim
     * camera on. Its field of view was learned as the follow camera's then, at once with the left stick
     * pushed (walk_n below): from there on the real follow camera counted as the special one, and the
     * view flew 100 degrees and 2000 units between the two at every hit and every L. */
    const int aim_hit = s_aiming && s_suspended && s_sp_aim;
    const int not_ours = never_ours(src);
    if (fov_ok && !s_btn_special && !aim_hit && !not_ours) fov_observe(fov);
    if (fov_ok && !s_btn_special && !aim_hit && follow_live(src)) {
        const float was = fov_standard();
        if (fabsf(fov - was) > 0.005f * fov) {
            fov_known(fov);
            static int n = 0;
            if (was > 0.0f && n++ < 100) fprintf(stderr, "twinstick: follow camera fov %.3f here (was %.3f)\n", fov, was);
        }
    }
    const float std = fov_standard();
    int by_fov = not_ours || (fov_ok && std > 0.0f && fabsf(fov - std) > 0.02f * std);
    {   /* After L is let go the game blends back over ten frames. A handgun hardly zooms, so its
         * field of view was within the 2% early in that blend: the direction was then taken from the
         * middle of it, and the view jumped when the game's follow camera really was back (#31,
         * quick presses). Wait until the field of view has arrived, or stopped changing. */
        static float pfov = 0.0f; static int still = 0;
        still = fabsf(fov - pfov) < 1e-5f ? still + 1 : 0; pfov = fov;
        if (fov_ok && std > 0.0f && s_suspended && s_sp_aim && !s_aiming && still < 3 &&
            s_ticks - s_rel_tick <= AIM_FRESH_REL && fabsf(fov - std) > 0.0005f * std) by_fov = 1;
    }
    {   /* A long look at another camera (the Overdive Room's computer, a boss intro) can make its
         * field of view "the standard"; then the real follow camera counted as special and the
         * right stick stopped turning it (issue #27). A "special" view while Aya is walked with
         * the left stick for a second is the follow camera: take its fov as the standard. */
        static int walk_n = 0;
        walk_n = by_fov && !not_ours && !s_btn_special && !aim_hit && s_moving ? walk_n + 1 : 0;
        if (walk_n > 30) {
            fov_known(fov);   /* ten more seconds of it didn't outweigh a long mission: the view flipped
                               * for one frame at every second of running in Liberation mode */
            walk_n = 0; by_fov = 0;
            fprintf(stderr, "twinstick: follow camera fov relearned (%.3f, was %.3f)\n", fov, std);
        }
    }
    const int special = s_btn_special || by_fov;
    if (special != s_suspended) {
        if (special && s_l_noaim && s_fv_ok) {       /* L, no aim: ease into the game's camera */
            memcpy(s_in_eye, s_fv_eye, sizeof(s_in_eye)); memcpy(s_in_tgt, s_fv_tgt, sizeof(s_in_tgt));
            s_in_on = 1; s_in_t0 = now_s();
        }
        if (!special) s_in_on = 0;
        if (!special && (s_style || s_soft || s_sp_aim) && s_sp_ok) {   /* the ease starts at the special camera's view */
            memcpy(s_bl_eye, s_sp_eye, sizeof(s_bl_eye)); memcpy(s_bl_tgt, s_sp_tgt, sizeof(s_bl_tgt));
            s_blend_on = 1; s_blend_t0 = now_s();
        }
        s_sp_ok = s_sp_aim = 0;
        static int n = 0;
        if (n++ < 400)
            fprintf(stderr, "twinstick: %s camera (fov %.3f, follow fov %.3f, %s)\n",
                    special ? "special" : "follow", fov, std,
                    s_btn_special ? "button held" : by_fov ? "fov differs" : "back to normal");
        s_suspended = special;
        if (special) s_sp_tick = s_ticks;
        s_ae_on = 0;
        s_soft = special && s_l_noaim;
    }
    if (special && (s_yaw_off != 0.0f || s_pitch_off != 0.0f)) {
        reset_offset("special camera");
        s_yaw_vel = s_pitch_vel = 0.0f;
    }
}

/* Free aim works where the game's aim camera follows the latched direction (rifles, handguns,
 * shotguns). The sniper scope and the launchers move their aim with the stick instead and ignore
 * it: when the view keeps looking elsewhere for half a second after the aim was moved, this aim
 * goes back to the stick (aim_stick; the mouse / right stick then drive the PSP stick). */
/* The aim camera trails a fast turn (right stick pushed all the way) by more than that, so a
 * view that is behind but still turning towards the aim counts as following; only a view that
 * stays put while the aim moves away is a miss (issue #30: a fast turn switched a rifle to the
 * stick, and the stick strafes). */
static void aim_check(uint32_t src) {
    static int miss = 0, pv_ok = 0;
    static float pv_yaw, pv_pitch;
    /* While she is hit the game drops the aim (flag 0, no pose for a second or more), so nothing can
     * follow: that looked like a scope, and the stick then walked her until L was let go. */
    if (!(s_free_aim && s_aiming && s_aim_active && s_aim_moved && aim_flag() && s_ticks - s_pose_tick <= 4)) { miss = pv_ok = 0; return; }
    const float dx = rdf(src + 0x20) - rdf(src + 0x10), dy = rdf(src + 0x24) - rdf(src + 0x14), dz = rdf(src + 0x28) - rdf(src + 0x18);
    const float h = sqrtf(dx * dx + dz * dz);
    if (h < 1.0f) return;
    const float vy = atan2f(dx, dz), vp = atan2f(dy, h);
    float d = vy - (s_aim_yaw + AIM_CAM_OFF);
    while (d > 3.14159265f) d -= 6.2831853f;
    while (d < -3.14159265f) d += 6.2831853f;
    const float dp = vp - s_aim_pitch;
    float my = pv_ok ? vy - pv_yaw : 0.0f;          /* how far the view turned since last frame */
    while (my > 3.14159265f) my -= 6.2831853f;
    while (my < -3.14159265f) my += 6.2831853f;
    const float mp = pv_ok ? vp - pv_pitch : 0.0f;
    pv_yaw = vy; pv_pitch = vp; pv_ok = 1;
    const int yaw_off = fabsf(d) > 0.2f && !(my * d < 0.0f && fabsf(my) > 0.005f);
    const int pitch_off = fabsf(s_aim_pitch) < 0.3f && fabsf(dp) > 0.25f && !(mp * dp < 0.0f && fabsf(mp) > 0.005f);
    const int off = yaw_off || pitch_off;
    { static int al = -1; if (al < 0) al = getenv("SR_AIMLOG") ? 1 : 0;
      if (al && fabsf(d) > 0.1f) fprintf(stderr, "aimlog: view behind %.3f (turned %.3f) pitch %.3f (%.3f) miss %d\n", d, my, dp, mp, miss); }
    miss = off ? miss + 1 : 0;
    if (miss > 15) {
        miss = 0; aim_release(); s_aim_stick = 1;
        fprintf(stderr, "twinstick: this aim doesn't follow free aim (scope / launcher): the stick moves it\n");
    }
}

/* Free aim, before the game first builds Aya's aim pose: it aims (and its aim camera looks)
 * along the direction it latched from her old facing when it saw L, for about three frames,
 * then the free aim takes over and the camera jumped (issue #15: a jolt when aiming starts).
 * Turn her and latch our direction from the start. hold_view: the special camera is already
 * showing, put our last follow view in it (otherwise rotate_camera shows ours anyway). */
static void early_aim_latch(uint32_t src, int hold_view) {
    if (!(s_free_aim && s_aiming && s_aim_pending && !s_aim_stick && aya_live() && !s_noaim_area &&
          s_ticks - s_l_tick <= NOAIM_TICKS && MEM_R32(s_aya + 0x434u) == 0xFFFFFFFFu)) return;
    const float y = s_aim_look - AIM_CAM_OFF;
    s_latched = 1;
    for (uint32_t o = 0x13a0; o <= 0x13b0; o += 0x10) { wrf(s_aya + o, sinf(y)); wrf(s_aya + o + 4, 0.0f); wrf(s_aya + o + 8, cosf(y)); }
    wrf(s_aya + 0x4c4, y);         /* her facing, and her root matrix it is read back from */
    wrf(s_aya + 0x20, cosf(y)); wrf(s_aya + 0x24, 0.0f); wrf(s_aya + 0x28, -sinf(y));
    wrf(s_aya + 0x40, sinf(y)); wrf(s_aya + 0x44, 0.0f); wrf(s_aya + 0x48, cosf(y));
    if (hold_view && s_style && s_view_ok)
        for (int i = 0; i < 3; i++) { wrf(src + 0x10 + 4 * i, s_view_eye[i]); wrf(src + 0x20 + 4 * i, s_view_tgt[i]); }
}

/* Show the view camera source at src part way from a remembered view (eye, target) to its own,
 * eased over BLEND_S from t0; *on drops to 0 once there. */
static void ease_view(uint32_t src, const float *eye, const float *tgt, double t0, int *on) {
    float k = (float)((now_s() - t0) / BLEND_S);
    if (k >= 1.0f || k < 0.0f) { *on = 0; return; }
    k = k * k * (3.0f - 2.0f * k);
    for (int i = 0; i < 3; i++) {
        const uint32_t e = src + 0x10 + 4 * i, t = src + 0x20 + 4 * i;
        wrf(e, eye[i] + (rdf(e) - eye[i]) * k);
        wrf(t, tgt[i] + (rdf(t) - tgt[i]) * k);
    }
}

/* The aim camera's cuts, smoothed (#31, #22: "the camera jolts"). When L locks on to an enemy the
 * game blends from its own camera to a view of the enemy over ten frames, in straight lines: the
 * point looked at passes close by the eye, so the view whips round, up to 120 degrees in one frame,
 * and the last frame jumps the rest of the way. On the PSP the camera is always behind Aya and the
 * turn is small; with a camera the player turned it isn't. When such a cut shows up right after L
 * is pressed or let go, or when the lock moves to another enemy, the view swings around Aya after
 * the game's one instead (a critically damped spring on its angles and distances) until it has caught
 * up, then the game's own view is shown untouched again. No cut, no smoothing: aiming by hand
 * is never delayed. */
#define AIM_FRESH     30         /* pad reads after L is pressed in which the aim camera may cut */
#define AIM_SETTLE    14         /* reads the spring stays soft: the game's blend takes ten */
#define AIM_SPRING    16.0f      /* 1/s: a turn takes about a quarter of a second */
#define AIM_TURN_MAX  5.0f       /* rad/s, about 290 degrees: to an enemy behind the camera it was up to 29 a frame */
#define AIM_CUT_ANG   0.12f      /* a cut: the view turns this much in one frame (radians) ... */
#define AIM_CUT_EYE   50.0f      /* ... or the eye moves this far */
enum { VS_YAW, VS_PITCH, VS_LEN, VS_AROUND, VS_R, VS_H, VS_N };   /* a view, as seen from Aya */
static float s_shown[6];                             /* the view last shown (eye, target) */
static float s_shown_vs[VS_N], s_shown_vel[VS_N];
static double s_shown_t;
static float s_ae_raw[6], s_ae_wrote[6];             /* the game's own aim view, and what we left in its place */
static int s_ae_live = 0, s_ae_lock_n = 0;           /* s_ae_live: aim camera frames so far */
static int s_ae_lost = 0;                            /* she was hit out of the aim, up to 4 frames ago */
static int s_ae_hand = 0;                            /* the stick is turning the aim: ease the rest only */
static int s_held = 0;                               /* classic: the last view was held (L down, no aim yet) */
static unsigned s_ae_until;
static uint32_t s_ae_lock;
static float s_ae_x[VS_N], s_ae_v[VS_N];
static float s_ae_to[VS_N], s_ae_aim;                /* where the spring went last frame, and the aim */
static int s_ae_moved = 0;                           /* ... with the player turning it */

static float wrap_pi(float a) {
    while (a > 3.14159265f) a -= 6.2831853f;
    while (a < -3.14159265f) a += 6.2831853f;
    return a;
}
static void view_rd(uint32_t src, float *v) {
    for (int i = 0; i < 3; i++) { v[i] = rdf(src + 0x10 + 4 * i); v[3 + i] = rdf(src + 0x20 + 4 * i); }
}
static void view_angles(const float *v, float *yaw, float *pitch, float *len) {
    const float x = v[3] - v[0], y = v[4] - v[1], z = v[5] - v[2], h = sqrtf(x * x + z * z);
    *yaw = atan2f(x, z); *pitch = atan2f(y, h); *len = sqrtf(h * h + y * y);
}
static int view_cut(const float *a, const float *b) {
    float ya, pa, la, yb, pb, lb;
    view_angles(a, &ya, &pa, &la); view_angles(b, &yb, &pb, &lb);
    const float x = b[0] - a[0], y = b[1] - a[1], z = b[2] - a[2];
    return fabsf(wrap_pi(yb - ya)) > AIM_CUT_ANG || fabsf(pb - pa) > AIM_CUT_ANG || x * x + y * y + z * z > AIM_CUT_EYE * AIM_CUT_EYE;
}
/* The view as angles and distances from Aya; angles unwrapped to lie next to those of ref. */
static void view_state(const float *v, const float *ref, float *o) {
    const float x = v[0] - rdf(s_aya + 0x50u), z = v[2] - rdf(s_aya + 0x58u);
    view_angles(v, &o[VS_YAW], &o[VS_PITCH], &o[VS_LEN]);
    o[VS_R] = sqrtf(x * x + z * z); o[VS_H] = v[1] - rdf(s_aya + 0x54u);
    /* the eye's side of Aya, opposite the way it looks; too close to her it has none */
    o[VS_AROUND] = o[VS_R] > 5.0f ? atan2f(-x, -z) : o[VS_YAW];
    o[VS_AROUND] = o[VS_YAW] + wrap_pi(o[VS_AROUND] - o[VS_YAW]);
    if (ref) {
        const float d = ref[VS_YAW] + wrap_pi(o[VS_YAW] - ref[VS_YAW]) - o[VS_YAW];
        o[VS_YAW] += d; o[VS_AROUND] += d;
        o[VS_AROUND] = ref[VS_AROUND] + wrap_pi(o[VS_AROUND] - ref[VS_AROUND]);
    }
}
static int view_sane(const float *x) {               /* no NaN / infinity from memory being loaded */
    for (int i = 0; i < VS_N; i++) if (!(fabsf(x[i]) < 1e6f)) return 0;
    return 1;
}
static void view_shown(uint32_t src) {               /* once per frame, after everything else */
    float x[VS_N]; const double t = now_s(); const float dt = (float)(t - s_shown_t);
    view_rd(src, s_shown); s_shown_t = t;
    if (!aya_live()) { s_shown_ok = 0; return; }
    view_state(s_shown, s_shown_ok ? s_shown_vs : NULL, x);
    if (!view_sane(x)) { s_shown_ok = 0; return; }   /* start afresh from the next good one */
    for (int i = 0; i < VS_N; i++) s_shown_vel[i] = s_shown_ok && dt > 0.01f && dt < 0.1f ? (x[i] - s_shown_vs[i]) / dt : 0.0f;
    memcpy(s_shown_vs, x, sizeof(x)); s_shown_ok = 1;
}

static void spring_start(void) {                     /* from the view shown last, at the speed it had */
    memcpy(s_ae_x, s_shown_vs, sizeof(s_ae_x)); memcpy(s_ae_v, s_shown_vel, sizeof(s_ae_v));
    s_ae_on = 1; s_ae_hand = s_ae_moved = 0; s_ae_until = s_ticks + AIM_SETTLE;
}
/* v: where to; replaced by the view to show. aim: no faster than AIM_TURN_MAX, however far it is. */
static void spring_step(float *v, int aim) {
    float to[VS_N], dt = (float)(now_s() - s_shown_t);
    if (dt < 0.005f) dt = 0.005f;
    if (dt > 0.07f) dt = 0.07f;
    const int over = (int)(s_ticks - s_ae_until);
    /* once the game's blend is over the spring stiffens, so it always catches up */
    const float w = AIM_SPRING * (over > 0 ? 1.0f + 0.25f * (float)over : 1.0f), ex = expf(-w * dt);
    view_state(v, s_ae_x, to);
    if (s_ae_hand) { s_ae_x[VS_YAW] = to[VS_YAW]; s_ae_x[VS_AROUND] = to[VS_AROUND]; s_ae_v[VS_YAW] = s_ae_v[VS_AROUND] = 0.0f; }
    /* The player took over during the swing: their turn goes through, only the rest is eased. The
     * game's own move off the enemy comes in the same frames, so no more than they turned the aim. */
    const int moved = aim && s_aim_moved && s_aim_active;
    if (moved && s_ae_moved && !s_ae_hand) {
        const float by = fmaxf(-0.35f, fminf(0.35f, wrap_pi(s_aim_yaw - s_ae_aim)));
        for (int i = VS_YAW; i <= VS_AROUND; i += VS_AROUND - VS_YAW) {
            const float t = to[i] - s_ae_to[i];
            if (t * by > 0.0f) s_ae_x[i] += fabsf(t) < fabsf(by) ? t : by;
        }
    }
    s_ae_moved = moved; s_ae_aim = s_aim_yaw; memcpy(s_ae_to, to, sizeof(to));
    for (int i = 0; i < VS_N; i++) {
        const float d = s_ae_x[i] - to[i], q = (s_ae_v[i] + w * d) * dt, x0 = s_ae_x[i];
        s_ae_v[i] = (s_ae_v[i] - w * q) * ex;
        s_ae_x[i] = to[i] + (d + q) * ex;
        if (aim && (i == VS_YAW || i == VS_PITCH || i == VS_AROUND) && fabsf(s_ae_x[i] - x0) > AIM_TURN_MAX * dt) {
            s_ae_v[i] = copysignf(AIM_TURN_MAX, s_ae_x[i] - x0); s_ae_x[i] = x0 + s_ae_v[i] * dt;
            if (over > -4) s_ae_until = s_ticks + 4;   /* still on the way: don't stiffen yet, it would stop dead */
        }
    }
    if (!view_sane(s_ae_x) || (over > 0 && fabsf(s_ae_x[VS_YAW] - to[VS_YAW]) < 0.01f && fabsf(s_ae_x[VS_PITCH] - to[VS_PITCH]) < 0.01f &&
         fabsf(s_ae_x[VS_R] - to[VS_R]) < 4.0f && fabsf(s_ae_x[VS_AROUND] - to[VS_AROUND]) * to[VS_R] < 4.0f) || over > 40)
        s_ae_on = 0;
    else {
        const float *x = s_ae_x, ch = cosf(x[VS_PITCH]) * x[VS_LEN];
        v[0] = rdf(s_aya + 0x50u) - sinf(x[VS_AROUND]) * x[VS_R];
        v[1] = rdf(s_aya + 0x54u) + x[VS_H];
        v[2] = rdf(s_aya + 0x58u) - cosf(x[VS_AROUND]) * x[VS_R];
        v[3] = v[0] + sinf(x[VS_YAW]) * ch; v[4] = v[1] + sinf(x[VS_PITCH]) * x[VS_LEN]; v[5] = v[2] + cosf(x[VS_YAW]) * ch;
    }
}

/* The pad is sampled at 60 Hz, between the game's reads too: when L comes up in the very frame the
 * aim camera appears (a tap of a tenth of a second), the game is still aiming in that frame. */
static int aim_held(void) { return s_aiming || s_ticks - s_rel_tick <= 1; }

/* L is held and the view camera's field of view is moving: that is the aim camera zooming, from
 * its first frame. Called every frame, to know the last one. */
static int aim_zooming(uint32_t src) {
    static float pfov = 0.0f; static uint32_t psrc = 0;
    const float fov = rdf(src + 0x50), d = fabsf(fov - pfov);
    const int same = src == psrc;
    pfov = fov; psrc = src;
    return same && aim_held() && !s_l_noaim && aya_live() && fov > 0.05f && fov < 4.0f && d > 0.0005f * fov && d < 0.1f * fov;
}

/* A wall behind her: the game's aim camera comes up to her from there and goes back out in a single
 * frame (354 -> 164 units while turning; its follow camera takes 20 a frame). Only that step is
 * eased, where the eye is from Aya as the view sees it (right, up, forward); the direction she aims
 * in is not touched, and everything slower goes straight through. */
#define WALL_STEP 40.0f        /* units in one frame that are a step ... */
#define WALL_CUT  450.0f       /* ... and too many to be one */
#define WALL_IN   22.0f        /* spring, 1/s: towards her, where the eye is in the wall meanwhile */
#define WALL_OUT  13.0f        /* back out again */
static float s_wall_was[3], s_wall_x[3], s_wall_v[3];   /* the game's offset last frame; ours on top, and its speed */
static int s_wall_on = 0;
static void wall_ease(float *v, int restart) {
    const float yaw = atan2f(v[3] - v[0], v[5] - v[2]), c = cosf(yaw), sn = sinf(yaw);
    const float dx = v[0] - rdf(s_aya + 0x50u), dz = v[2] - rdf(s_aya + 0x58u);
    const float now[3] = { dx * c - dz * sn, v[1] - rdf(s_aya + 0x54u), dx * sn + dz * c };
    float j[3], n = 0.0f, r = 0.0f;
    for (int i = 0; i < 3; i++) { j[i] = now[i] - s_wall_was[i]; n += j[i] * j[i]; r += s_wall_x[i] * s_wall_x[i]; }
    memcpy(s_wall_was, now, sizeof(now));
    if (restart || !(n < 1e12f) || !(r < WALL_CUT * WALL_CUT)) { s_wall_on = 0; }
    else if (n > WALL_STEP * WALL_STEP && n < WALL_CUT * WALL_CUT) {
        for (int i = 0; i < 3; i++) s_wall_x[i] -= j[i];
        s_wall_on = 1;
    }
    if (!s_wall_on) { memset(s_wall_x, 0, sizeof(s_wall_x)); memset(s_wall_v, 0, sizeof(s_wall_v)); return; }
    const float dt = fminf(0.07f, fmaxf(0.005f, (float)(now_s() - s_shown_t)));
    const float w = s_wall_x[2] < 0.0f ? WALL_IN : WALL_OUT, ex = expf(-w * dt);   /* still further back than the game: on the way in */
    r = 0.0f;
    for (int i = 0; i < 3; i++) {
        const float q = (s_wall_v[i] + w * s_wall_x[i]) * dt;
        s_wall_v[i] = (s_wall_v[i] - w * q) * ex; s_wall_x[i] = (s_wall_x[i] + q) * ex; r += s_wall_x[i] * s_wall_x[i];
    }
    if (r < 1.0f) s_wall_on = 0;
    const float ox = s_wall_x[0] * c + s_wall_x[2] * sn, oz = s_wall_x[2] * c - s_wall_x[0] * sn;
    v[0] += ox; v[3] += ox; v[1] += s_wall_x[1]; v[4] += s_wall_x[1]; v[2] += oz; v[5] += oz;
}

static void aim_ease(uint32_t src) {
    const float fov = rdf(src + 0x50), std = fov_standard();
    if (!(aim_held() || s_sp_aim) || s_l_noaim || !s_shown_ok || !aya_live() ||
        (std > 0.0f && fov < 0.5f * std)) {          /* a scope: its view is meant to cut */
        s_ae_live = s_ae_on = 0; return;
    }
    float v[6]; view_rd(src, v);
    if (s_ae_live && memcmp(v, s_ae_wrote, sizeof(v)) == 0) memcpy(v, s_ae_raw, sizeof(v));   /* not rewritten: ours */
    const uint32_t lock = MEM_R32(s_aya + 0x434u);
    if (!s_ae_live) { memcpy(s_ae_raw, s_shown, sizeof(v)); s_ae_lock = lock; s_ae_lock_n = s_ae_lost = 0; }
    if (lock != s_ae_lock) { s_ae_lock = lock; s_ae_lock_n = 6; } else if (s_ae_lock_n) s_ae_lock_n--;
    /* A hit takes the aim away for a second or more, and a stick held through it turns the aim unseen:
     * when the aim is back the game's camera went after it at up to 15 degrees a frame. */
    if (s_aiming && s_aim_active && !aim_flag()) s_ae_lost = 4; else if (s_ae_lost) s_ae_lost--;
    const int fresh = s_aiming ? s_ticks - s_l_tick <= AIM_FRESH && !s_aim_moved : s_ticks - s_rel_tick <= AIM_FRESH_REL;
    if (!s_ae_on && (fresh || s_ae_lock_n || s_ae_lost) && view_cut(s_ae_raw, v)) spring_start();
    /* Aiming starts level, also when the camera was looking down at her from close by (near a wall):
     * up to 18 degrees in one frame. With the stick already turning the aim, that is eased too, but
     * the turn itself is the player's and goes straight through (#31). */
    else if (!s_ae_on && s_aiming && s_aim_moved && s_ae_live <= 2 && view_cut(s_ae_raw, v)) { spring_start(); s_ae_hand = 1; }
    /* A locked enemy that leaps past close by turns the view as fast as a cut. */
    else if (!s_ae_on && s_aiming && !s_aim_moved && s_ae_live && lock != 0xFFFFFFFFu) {
        float a[3], b[3]; view_angles(s_ae_raw, &a[0], &a[1], &a[2]); view_angles(v, &b[0], &b[1], &b[2]);
        const float dt = fminf(0.07f, fmaxf(0.016f, (float)(now_s() - s_shown_t)));
        if (fabsf(wrap_pi(b[0] - a[0])) > AIM_TURN_MAX * dt) spring_start();
    }
    memcpy(s_ae_raw, v, sizeof(v)); s_ae_live++;
    wall_ease(v, s_ae_on || s_ae_live <= 1 || !s_aiming);
    if (s_ae_on) spring_step(v, 1);
    for (int i = 0; i < 3; i++) { wrf(src + 0x10 + 4 * i, v[i]); wrf(src + 0x20 + 4 * i, v[3 + i]); }
    memcpy(s_ae_wrote, v, sizeof(v));
}

/* Widescreen cameras set up through cam_setup: the camera object keeps its aspect at +0x570
 * (also used by the game's own visibility test) and rebuilds its projection when the byte at
 * +0x680 is set (0x08B43704). The window can change shape after that (maximized, fullscreen,
 * Aspect ratio switched in the Esc menu): give those cameras the new aspect then, or the game
 * keeps rendering and culling for the old shape and ge.c has to squeeze it (issue #22: at 32:9
 * after starting in a 16:9 window, walls and shop windows came apart). */
#define WS_CAMS 16
static uint32_t s_ws_cam[WS_CAMS];
static float s_ws_cam_a[WS_CAMS];   /* the aspect we gave it */
static void ws_cam_note(uint32_t cam, float a) {
    int f = -1;
    for (int i = 0; i < WS_CAMS; i++) {
        if (s_ws_cam[i] == cam) { f = i; break; }
        if (f < 0 && !s_ws_cam[i]) f = i;
    }
    if (f < 0) { memmove(s_ws_cam, s_ws_cam + 1, (WS_CAMS - 1) * sizeof *s_ws_cam);
                 memmove(s_ws_cam_a, s_ws_cam_a + 1, (WS_CAMS - 1) * sizeof *s_ws_cam_a); f = WS_CAMS - 1; }
    s_ws_cam[f] = cam; s_ws_cam_a[f] = a;
}
static void ws_cam_follow(float want) {
    static float last = 0.0f;
    if (want == last) return;
    last = want;
    for (int i = 0; i < WS_CAMS; i++) {
        const uint32_t c = s_ws_cam[i];
        if (!c) continue;
        /* only while it still holds what we gave it (a freed or reused object won't) */
        if (rdf(c + 0x570u) != s_ws_cam_a[i] || MEM_R8(c + 0x680u) > 1) { s_ws_cam[i] = 0; continue; }
        if (s_ws_cam_a[i] == want) continue;
        wrf(c + 0x570u, want); MEM_W8(c + 0x680u, 1);
        if (getenv("SR_WSLOG")) fprintf(stderr, "widescreen: camera 0x%08x aspect %.4f -> %.4f\n", c, s_ws_cam_a[i], want);
        s_ws_cam_a[i] = want;
    }
}

/* SR_LOCKLOG=1: the game's lock-on, once a frame: its state, the camera it picks an enemy with
 * (Aya + 0x168c), the view, the aim; and every enemy it may pick when the lock changes. */
static void lock_log_node(uint32_t n, const float *e, float cy, int depth) {
    if (depth > 40 || n < 0x08800000u || n >= 0x0A000000u - 0x40u) return;
    const uint32_t p = MEM_R32(n + 0x14u);
    if (p >= 0x08800000u && p < 0x0A000000u - 16u) {
        const float x = rdf(p) - e[0], y = rdf(p + 4) - e[1], z = rdf(p + 8) - e[2], h = sqrtf(x * x + z * z);
        fprintf(stderr, "locklog:   enemy %x flags %x at %.0f %.0f %.0f: %.0f away, up %.2f, camera off %.2f, view off %.2f\n", MEM_R32(n + 0x10u), MEM_R32(n + 0x18u),
                rdf(p), rdf(p + 4), rdf(p + 8), h, atan2f(y, h), wrap_pi(atan2f(x, z) - cy), wrap_pi(atan2f(x, z) - s_view_look));
    }
    lock_log_node(MEM_R32(n + 8u), e, cy, depth + 1); lock_log_node(MEM_R32(n + 12u), e, cy, depth + 1);
}
static void lock_log(void) {
    static int on = -1; if (on < 0) on = getenv("SR_LOCKLOG") ? 1 : 0;
    if (!on || !s_aya) return;
    const uint32_t c = MEM_R32(s_aya + 0x168cu), lock = MEM_R32(s_aya + 0x434u);
    static uint32_t plock = 0xFFFFFFFFu; static int pf = 0;
    const int first = MEM_R8(s_aya + 0x1621u);
    if (c < 0x08800000u || c >= 0x0A000000u - 0x60u) return;
    const float e[3] = { rdf(c + 0x10), rdf(c + 0x14), rdf(c + 0x18) }, a = atan2f(rdf(c + 0x20) - e[0], rdf(c + 0x28) - e[2]);
    static unsigned n = 0; n++;                      /* frames: the pad reads stand still with the camera off */
    fprintf(stderr, "locklog: n %u tick %u L+%u lock %x sel %d flag %x cam %x/%x yaw %.3f view %.3f aim %.3f %.3f face %.3f point %.0f %.0f %.0f gun %.0f %.0f %.0f moved %d keys %x\n", n, s_ticks,
            s_ticks - s_l_tick, lock, first, MEM_R32(s_aya + 0x1580u), c, MEM_R32(ADDR_CAMERA_PTR), a, s_view_look, atan2f(rdf(s_aya + 0x13a0), rdf(s_aya + 0x13a8)), rdf(s_aya + 0x13a4),
            atan2f(rdf(s_aya + 0x40), rdf(s_aya + 0x48)), rdf(s_aya + 0x1340), rdf(s_aya + 0x1344), rdf(s_aya + 0x1348), rdf(s_aya + 0x2f0), rdf(s_aya + 0x2f4), rdf(s_aya + 0x2f8), s_aim_moved, MEM_R32(s_aya + 0xf80u));
    if (lock != plock || (first && !pf)) {
        const uint32_t m = MEM_R32(0x08C3C64Cu), end = m >= 0x08800000u && m < 0x0A000000u - 0x100u ? MEM_R32(m + 0xF8u) : 0;
        if (end >= 0x08800000u && end < 0x0A000000u - 16u) lock_log_node(MEM_R32(end + 4u), e, a, 0);
    }
    plock = lock; pf = first;
}

int sr_func_hook(CpuState *s, uint32_t addr) {
    /* code mods (mods/<name>/, compiled in by scripts/build.sh) come first and may replace */
    { extern int sr_mods_hook(CpuState *s, uint32_t addr); if (sr_mods_hook(s, addr)) return 1; }
    {   extern float g_ge_ws;
        ws_cam_follow(480.0f / 272.0f * (g_ge_ws > 1.0f ? g_ge_ws : 1.0f)); }
    /* Widescreen: give the game's cameras the window's aspect ratio, so it renders and culls
     * a wider view itself (ge.c then only squeezes draws that still use the PSP's 480:272). */
    if (addr == HOOK_CAM_PROJECTION || addr == HOOK_CAM_SETUP) {
        extern float g_ge_ws;
        const float psp = 480.0f / 272.0f, want = psp * (g_ge_ws > 1.0f ? g_ge_ws : 1.0f);
        if (addr == HOOK_CAM_SETUP) {
            if (fabsf(s->f[13] - psp) < 0.01f) { s->f[13] = want; ws_cam_note(s->r[4], want); }
        } else {
            uint32_t w = MEM_R32(s->r[4] + 0x264u); float a; memcpy(&a, &w, 4);
            if (fabsf(a - psp) < 0.01f || a > psp) { memcpy(&w, &want, 4); MEM_W32(s->r[4] + 0x264u, w); }
        }
        if (getenv("SR_WSLOG")) fprintf(stderr, "widescreen: camera %s 0x%08x aspect -> %.4f\n",
                                        addr == HOOK_CAM_SETUP ? "setup" : "projection", s->r[4], want);
        return 0;
    }
    init_once();
    if (addr == HOOK_PLAYER_POSE && s->r[4] != s_aya) {   /* her object, also with the camera off */
        s_aya = s->r[4];
        if (getenv("SR_FACELOG")) fprintf(stderr, "face: Aya at 0x%08x\n", s_aya);
    }
    if (addr == HOOK_PLAYER_POSE) lock_log();
    if (!s_on) return 0;
    switch (addr) {
    case HOOK_CAMERA_DERIVE:   /* a0 = camera object base (logic camera) */
        s_hook_tick = s_ticks;
        if (!s_suspended && s->r[4] == MEM_R32(ADDR_CAMERA_PTR) + ADDR_CAMERA_EYE_OFF - 0x10u)
            rotate_camera(s->r[4], "logic camera");
        break;
    case HOOK_CAMERA_COPY:     /* copy(dst = a0, src = a1): the view camera's source */
        s_hook_tick = s_ticks;
        if (s->r[4] == MEM_R32(ADDR_VIEWCAM_PTR) && s->r[5] != s->r[4]) {
            /* Aya can start aiming after this frame's pad read, and the aim camera is live at once:
             * the pad's answer is a frame old. That frame counted as a cut in the follow camera, and
             * our view was rebuilt around the aim camera's target, 640 units off, at every L with a
             * handgun (#31). Other weapons zoom faster, so their field of view gave them away.
             * Getting up from a dodge roll, or while she is hit, even the flag comes later than the
             * aim camera: the same cut again, so its zoom counts too. */
            const int zoom = aim_zooming(s->r[5]);
            if (zoom) s_aim_cam = 1;
            if (zoom || (aim_held() && aim_flag())) s_btn_special = 1;
            if (cam_number(s->r[5]) == CAM_GUNNER) s_gun_tick = s_ticks;
            own_view(s->r[5]);
            check_cut(s->r[5]);
            update_special(s->r[5]);
            if (!s_suspended) {
                rotate_camera(s->r[5], "view camera source");
                const uint32_t src = s->r[5];       /* where the picture looks: the free aim's start */
                early_aim_latch(src, 0);            /* L held, aim pose not started yet */
                if (!s_style && s_blend_on) {       /* classic, back from L-no-aim: ease (modern: rotate_camera) */
                    if (s_yaw_off != 0.0f || s_pitch_off != 0.0f) {   /* the stick took over: the rest on the spring */
                        s_blend_on = 0; if (s_shown_ok && aya_live()) spring_start();
                    }
                    else ease_view(src, s_bl_eye, s_bl_tgt, s_blend_t0, &s_blend_on);
                }
                /* classic: the game turns its camera behind Aya the moment L is pressed, before we
                 * can know whether she aims; hold the last view until then (then the aim camera
                 * or the ease into the game's camera takes over) */
                if (!s_style && s_aiming && s_fv_ok && !s_noaim_area && s_ticks - s_l_tick <= NOAIM_TICKS &&
                    !(s_pose_tick && s_pose_tick - s_l_tick < 0x80000000u)) {
                    for (int i = 0; i < 3; i++) { wrf(src + 0x10 + 4 * i, s_fv_eye[i]); wrf(src + 0x20 + 4 * i, s_fv_tgt[i]); }
                    s_held = 1; s_ae_on = 0;
                } else {
                    /* L let go again before the aim began: the game has turned its camera meanwhile,
                     * swing over to it instead of cutting there (#31) */
                    if (s_held && s_shown_ok && aya_live()) spring_start();
                    s_held = 0;
                    if (s_ae_on && s_shown_ok && aya_live()) {
                        float v[6]; view_rd(src, v); spring_step(v, 0);
                        for (int i = 0; i < 3; i++) { wrf(src + 0x10 + 4 * i, v[i]); wrf(src + 0x20 + 4 * i, v[3 + i]); }
                    } else s_ae_on = 0;
                    for (int i = 0; i < 3; i++) { s_fv_eye[i] = rdf(src + 0x10 + 4 * i); s_fv_tgt[i] = rdf(src + 0x20 + 4 * i); }
                    s_fv_ok = 1;
                }
                const float dx = rdf(src + 0x20) - rdf(src + 0x10), dz = rdf(src + 0x28) - rdf(src + 0x18);
                if (dx * dx + dz * dz > 1.0f) { s_view_look = atan2f(dx, dz); s_view_look_ok = 1; }
                /* the aim starts six frames after L: with the right stick held the view has turned on
                 * by then, and it swung back to where it looked at the press (#31) */
                if (s_aim_pending && s_aiming) s_aim_look = s_view_look;
            } else {
                const uint32_t src = s->r[5];       /* the special camera's view, for the ease back */
                if (getenv("SR_VIEWLOG")) fprintf(stderr, "viewlog: game's special view fov %.3f eye %.0f %.0f %.0f tgt %.0f %.0f %.0f\n", rdf(src + 0x50),
                    rdf(src + 0x10), rdf(src + 0x14), rdf(src + 0x18), rdf(src + 0x20), rdf(src + 0x24), rdf(src + 0x28));
                if (s_in_on) ease_view(src, s_in_eye, s_in_tgt, s_in_t0, &s_in_on);
                aim_check(src);                     /* the game's own view, before ours goes in */
                /* L again while the last aim still zooms back (quick presses, dodge rolls): that view
                 * has moved on from our last follow view, putting it back was a jump */
                early_aim_latch(src, s_sp_tick - s_l_tick < 0x80000000u);
                aim_ease(src);
                for (int i = 0; i < 3; i++) { s_sp_eye[i] = rdf(src + 0x10 + 4 * i); s_sp_tgt[i] = rdf(src + 0x20 + 4 * i); }
                s_sp_ok = 1; if (aim_held() && !s_l_noaim) s_sp_aim = 1;
                /* ... and the new aim starts where the last one looked, not where the camera did before it */
                const float lx = s_sp_tgt[0] - s_sp_eye[0], lz = s_sp_tgt[2] - s_sp_eye[2];
                if (s_sp_aim && !s_aiming && lx * lx + lz * lz > 1.0f) s_view_look = atan2f(lx, lz);
            }
            if (!s_suspended) { s_ae_live = 0; if (s_style) s_ae_on = 0; }
            else s_held = 0;
            view_shown(s->r[5]);
            { extern void sr_report_view(uint32_t, uint32_t, int, unsigned); sr_report_view(s->r[5], aya_live() ? s_aya : 0, s_suspended, s_ticks); }   /* bug reports (F9) */
            static int vl = -1; if (vl < 0) vl = getenv("SR_VIEWLOG") ? 1 : 0;   /* the view shown, every frame */
            if (vl) {
                const uint32_t v = s->r[5];
                fprintf(stderr, "viewlog: tick %u yaw %.3f %s eye %.1f %.1f %.1f tgt %.1f %.1f %.1f aya %.1f %.1f %.1f lock %08x src %08x\n", s_ticks,
                        atan2f(rdf(v + 0x20) - rdf(v + 0x10), rdf(v + 0x28) - rdf(v + 0x18)), s_suspended ? "special" : "follow",
                        rdf(v + 0x10), rdf(v + 0x14), rdf(v + 0x18), rdf(v + 0x20), rdf(v + 0x24), rdf(v + 0x28),
                        s_aya ? rdf(s_aya + 0x50) : 0.0f, s_aya ? rdf(s_aya + 0x54) : 0.0f, s_aya ? rdf(s_aya + 0x58) : 0.0f,
                        aya_live() ? MEM_R32(s_aya + 0x434u) : 0u, v);
            }
        }
        break;
    case HOOK_CAM_COLLIDE:     /* a1 = start, a2 = offset to the eye (follow camera's wall sweep) */
        cam_collide(s);
        break;
    case HOOK_PLAYER_POSE:     /* a0 = Aya's object */
        s_aya = s->r[4]; s_aya_tick = s_ticks ? s_ticks : 1;
        {   /* SR_FACEWATCH=1: report the code that writes her facing (debugging movement) */
            static int fw = -1; if (fw < 0) fw = getenv("SR_FACEWATCH") ? 1 : 0;
            if (fw == 1 && s_aya) { extern void sr_watch_set(uint32_t); sr_watch_set(s_aya + 0x4c6); fw = 2; }
            static int rw = -1; if (rw < 0) rw = getenv("SR_READWATCH") ? 1 : 0;   /* readers of her stick copy */
            if (rw == 1 && s_aya) { extern void sr_readwatch_set(uint32_t, uint32_t); extern int g_sr_dbg; sr_readwatch_set(s_aya + 0xe88, 0x10); g_sr_dbg = 1; rw = 2; }
        }
        break;
    case HOOK_MAT_FROM_YAW:    /* a0 = object, $f13 = its facing */
        if (s->r[4] != s_aya || !s_aya) break;
        if (s_aiming && aim_flag()) s_pose_tick = s_ticks ? s_ticks : 1;
        if (!s_free_aim || !s_aiming || s_aim_stick || !aim_flag()) { aim_release(); break; }   /* the game keeps the facing from her matrix */
        {
            /* The game's lock-on (Aya + 0x434: the target, -1 = none) picks an enemy when L is
             * pressed near one; its aim point is then the enemy. Free aim leaves that alone until
             * the mouse / right stick moves the aim, then drops the lock and aims by hand. */
            const uint32_t lock = s_aya + 0x434u;
            if (!s_aim_moved && MEM_R32(lock) != 0xFFFFFFFFu) {
                s_aim_active = s_aim_pending = 0;   /* when the aim moves, start from the lock-on */
                break;
            }
            if (!s_aim_active) {
                if (s_aim_pending) s_aim_yaw = s_aim_look - AIM_CAM_OFF;   /* where the camera looked */
                else s_aim_yaw = s->f[13];                                   /* from the lock-on */
                s_aim_pitch = 0.0f; s_aim_active = 1;
                static int n = 0;
                if (n++ < 40) fprintf(stderr, "twinstick: free aim %s (Aya %.2f -> %.2f)\n",
                                      s_aim_pending ? "from the camera" : "takes over from the lock-on", s->f[13], s_aim_yaw);
            }
            s_aim_pending = 0;
            if (s_aim_moved) MEM_W32(lock, 0xFFFFFFFFu);
        }
        if (s_aim_active) {
            /* Absolute: the game reads her facing back from the matrix every frame, so an added
             * turn would add up. */
            s->f[13] = s_aim_yaw;
            aim_latch();
        }
        break;
    default: break;
    }
    return 0;
}
