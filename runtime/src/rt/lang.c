/* The language of what the port itself draws: the Esc menu, the save / load lists, the short
 * messages in the corner. The code that makes those lines writes English; sdl3vk.c passes each
 * line through sr_tr() when it draws it, so logs, bug reports and tests stay English.
 *
 * launcher.cfg language=auto (Windows' display language) | en | zh, shared with the launcher
 * (runtime/src/launcher/lang.h) and changed in the Esc menu. SR_LANG=en|zh overrides it (tests);
 * SR_LANGLOG=1 logs every line that has no translation. This file is UTF-8. */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lang.h"

#define LANG_CFG "launcher.cfg"

/* A key is a whole line or one tab-separated field of it, without leading spaces. %s stands for
 * any text, which is translated too, and goes into the translation's %s in the same order. "#" in
 * front: only as a title (Delete is also a key's name). First match wins. */
static const char *const k_zh[][2] = {
    /* settings menu */
    { "Settings  (paused)   v%s  -  %s available", "设置（已暂停）  v%s  -  有新版本 %s" },
    { "Settings  (game paused)   v%s", "设置（游戏已暂停）  v%s" },
    { "Resume", "继续游戏" },
    { "Controls...", "操作设置…" },
    { "Cheats...", "作弊…" },
    { "Language:  %s", "语言 (Language)：%s" },
    { "Auto (as Windows)", "自动（跟随 Windows）" },
    { "Camera style:  %s", "镜头模式：%s" },
    { "Classic (orbit, returns behind Aya)", "经典（环绕，自动回到角色背后）" },
    { "Modern (over the shoulder, free look)", "现代（越肩，自由视角）" },
    { "Centred (Aya in the middle, free look)", "居中（角色在画面中央，自由视角）" },
    { "Free aim (mouse / right stick while aiming):  %s", "自由瞄准（瞄准时用鼠标 / 右摇杆）：%s" },
    { "Left stick:  %s", "左摇杆：%s" },
    { "Full analog (runs where you point)", "全向（推向哪里就跑向哪里）" },
    { "Original (runs straight within ~35 deg)", "原版（约 35 度内按直线跑）" },
    { "Camera speed left/right:  %s", "镜头速度 左右：%s" },
    { "Camera speed up/down:  %s", "镜头速度 上下：%s" },
    { "Invert camera left/right:  %s", "镜头左右反转：%s" },
    { "Invert camera up/down:  %s", "镜头上下反转：%s" },
    { "Camera returns behind Aya:  %s", "镜头自动回到角色背后：%s" },
    { "Resolution:  Auto  (now %s)%s", "分辨率：自动（当前 %s）%s" },
    { "Resolution:  %s  (%s)%s", "分辨率：%s（%s）%s" },
    { "(restart to apply)", "（重启游戏后生效）" },
    { "Aspect ratio:  %s", "画面比例：%s" },
    { "Fill the window (wider view)", "填满窗口（视野更宽）" },
    { "Frame rate:  %s", "帧率：%s" },
    { "60 (smooth)", "60（流畅）" },
    { "30 (original)", "30（原版）" },
    { "Skip intro at start:  %s", "启动时跳过片头：%s" },
    { "Glow effect (bloom):  %s", "泛光效果：%s" },
    { "On (original)", "开（原版）" },
    { "Texture filtering (3D):  %s", "材质过滤（3D）：%s" },
    { "Texture filtering (HUD / menus):  %s", "材质过滤（界面 / 菜单）：%s" },
    { "As the game sets it", "由游戏决定" },
    { "Sharp (nearest)", "锐利（邻近）" },
    { "Smooth (bilinear)", "平滑（双线性）" },
    { "Texture upscaling:  %s", "材质放大：%s" },
    { "Button prompts:  %s", "按键图标：%s" },
    { "PSP (original)", "PSP（原版）" },
    { "Show FPS counter:  %s", "显示帧率：%s" },
    { "Check for updates at start:  %s", "启动时检查更新：%s" },
    { "Fullscreen:  %s", "全屏：%s" },
    { "Save screenshot  (F12)", "保存截图（F12）" },
    { "Save bug report  (%s)", "保存错误报告（%s）" },
    { "Save bug report", "保存错误报告" },
    { "Quit game", "退出游戏" },
    { "Esc / B: back     Enter / A: select     Left / Right: change", "Esc / B：返回     Enter / A：选择     左 / 右：更改" },
    { "On", "开" }, { "Off", "关" }, { "Original", "原版" },
    /* Controls page */
    { "Controls", "操作设置" },
    { "Action", "动作" }, { "Key / mouse", "键盘 / 鼠标" }, { "Controller", "手柄" },
    { "Reset to defaults", "恢复默认" },
    { "Back", "返回" },
    { "[ press... ]", "[ 请按键… ]" },
    { "[ %s ]", "[ %s ]" },
    { "Press the new key or mouse button   (Esc: cancel)", "请按新的键盘按键或鼠标按键（Esc：取消）" },
    { "Press the new controller button   (Guide: cancel)", "请按新的手柄按键（Guide：取消）" },
    { "Enter / A: change     Delete / X: clear     Esc / B: back", "Enter / A：更改     Delete / X：清除     Esc / B：返回" },
    { "Cross", "× 键" }, { "Circle", "○ 键" }, { "Square", "□ 键" }, { "Triangle", "△ 键" },
    { "D-pad up", "方向键 上" }, { "D-pad down", "方向键 下" }, { "D-pad left", "方向键 左" }, { "D-pad right", "方向键 右" },
    { "Move forward", "向前移动" }, { "Move back", "向后移动" }, { "Move left", "向左移动" }, { "Move right", "向右移动" },
    { "Camera up", "镜头向上" }, { "Camera down", "镜头向下" }, { "Camera left", "镜头向左" }, { "Camera right", "镜头向右" },
    { "Camera behind Aya", "镜头转到角色背后" },
    { "Mouse Left", "鼠标左键" }, { "Mouse Middle", "鼠标中键" }, { "Mouse Right", "鼠标右键" },
    { "Mouse 4", "鼠标侧键 4" }, { "Mouse 5", "鼠标侧键 5" },
    { "LS click", "按下左摇杆" }, { "RS click", "按下右摇杆" },
    { "Mouse camera (click the window)", "鼠标控制镜头" },
    { "Mouse sensitivity", "鼠标灵敏度" },
    { "Mouse invert up/down", "鼠标上下反转" },
    { "Mouse buttons (as bound above)", "启用鼠标按键" },
    { "Left stick deadzone", "左摇杆死区" },
    { "Right stick deadzone", "右摇杆死区" },
    { "Smooth WASD turning", "WASD 平滑转向" },
    /* Cheats page */
    { "Cheats", "作弊" },
    { "No damage (infinite health)", "不受伤害（无限生命）" },
    { "Infinite ammo", "无限弹药" },
    { "Infinite grenades", "无限手榴弹" },
    { "Infinite Liberation", "无限 Liberation" },
    { "Max BP (999,999)", "最大 BP (999,999)" },
    { "(prepare the game again)", "（需要重新准备游戏）" },
    { "All off", "全部关闭" },
    { "They stay on until you switch them off (cheats.cfg).", "开启后会一直有效，直到手动关闭（cheats.cfg）。" },
    { "Enter / A: on / off     Esc / B: back", "Enter / A：开 / 关     Esc / B：返回" },
    /* save / load lists (savedata.c) */
    { "#Save", "保存" }, { "#Load", "读取" }, { "#Delete", "删除" },
    { "Slot %s     New Data", "存档位 %s     新存档" },
    { "Slot %s     %s", "存档位 %s     %s" },
    { "Saved data     %s", "存档     %s" },
    { "There is no saved data.", "没有存档。" },
    { "Any button: back", "按任意键返回" },
    { "%s / Enter: select     %s / Backspace: back", "%s / Enter：选择     %s / Backspace：返回" },
    { "Circle (%s)", "○ (%s)" }, { "Cross (%s)", "× (%s)" },
    { "Delete this saved data?", "要删除这个存档吗？" },
    { "Overwrite this saved data?", "要覆盖这个存档吗？" },
    { "Yes", "是" }, { "No", "否" }, { "OK", "确定" },
    { "This save is encrypted and can't be read", "这个存档已加密，无法读取" },
    { "It was made on a PSP or in PPSSPP, and the port only reads plain saves.", "它来自 PSP 或 PPSSPP，而本移植版只能读取未加密的存档。" },
    { "In PPSSPP: Settings > System, turn off save data encryption,", "请在 PPSSPP 的“设置 > 系统”中关闭存档加密，" },
    { "load your save there and save once, then copy that save folder here.", "在那里读取存档并重新保存一次，再把存档文件夹复制到这里。" },
    { "Enter / A: OK", "Enter / A：确定" },
    /* messages in the corner */
    { "Game saved  (slot %s)", "游戏已保存（存档位 %s）" },
    { "Game saved", "游戏已保存" },
    { "Save failed", "保存失败" },
    { "Screenshot saved (%s)", "截图已保存（%s）" },
    { "Screenshot failed", "截图失败" },
    { "Saving a bug report...", "正在保存错误报告…" },
    { "Bug report saved: %s", "错误报告已保存：%s" },
    { "Bug report incomplete (disk full?): %s", "错误报告不完整（磁盘已满？）：%s" },
    { "Bug report not saved: can't write to the game's folder", "错误报告未保存：无法写入游戏文件夹" },
    { "Bug report not saved: out of memory", "错误报告未保存：内存不足" },
    { "Update available: %s  (you have v%s)", "有新版本：%s（当前 v%s）" },
};

static int s_lang = -1;                        /* 0 auto, 1 English, 2 Chinese; -1 not read yet */

int sr_lang_get(void) {
    if (s_lang >= 0) return s_lang;
    s_lang = 0;
    FILE *f = fopen(LANG_CFG, "r");
    if (f) {
        char line[256], v[16];
        while (fgets(line, sizeof(line), f))
            if (sscanf(line, " language = %15s", v) == 1) s_lang = !_stricmp(v, "en") ? 1 : !_stricmp(v, "zh") ? 2 : 0;
        fclose(f);
    }
    return s_lang;
}

void sr_lang_set(int lang) {                   /* keeps the file's other lines */
    static const char *const id[3] = { "auto", "en", "zh" };
    static char keep[32][256]; int n = 0; char v[16];
    if (lang < 0 || lang > 2) lang = 0;
    s_lang = lang;
    FILE *f = fopen(LANG_CFG, "r");
    if (f) {
        while (n < 32 && fgets(keep[n], sizeof(keep[n]), f)) if (sscanf(keep[n], " language = %15s", v) != 1) n++;
        fclose(f);
    }
    if (!(f = fopen(LANG_CFG, "w"))) return;
    for (int i = 0; i < n; i++) fputs(keep[i], f);
    fprintf(f, "language=%s\n", id[lang]);
    fclose(f);
}

int sr_lang_zh(void) {
    static int env = -1, win = -1;
    if (env < 0) { const char *e = getenv("SR_LANG"); env = !e || !*e ? 0 : !_stricmp(e, "zh") ? 2 : 1; }
    if (win < 0) win = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
    const int l = env ? env : sr_lang_get();
    return l == 2 || (l == 0 && win);
}

static void add(char *out, int cap, const char *s, int len) {
    int n = (int)strlen(out);
    if (len > cap - 1 - n) len = cap - 1 - n;
    if (len > 0) { memcpy(out + n, s, (size_t)len); out[n + len] = 0; }
}

/* text against a key with %s: where each one starts and how long it is; 0 = no match */
static int match(const char *key, const char *text, const char *arg[4], int len[4], int *n) {
    *n = 0;
    for (;;) {
        const char *p = strstr(key, "%s");
        const size_t lit = p ? (size_t)(p - key) : strlen(key);
        if (strncmp(text, key, lit)) return 0;
        text += lit;
        if (!p) return *text == 0;
        if (*n == 4) return 0;
        key = p + 2;
        const char *q = strstr(key, "%s");     /* the fixed text after it says where it ends */
        const size_t next = q ? (size_t)(q - key) : strlen(key), left = strlen(text);
        const char *e = text;
        if (!q) { if (left < next) return 0; e = text + left - next; }
        else for (; strncmp(e, key, next); e++) if (!*e) return 0;
        arg[*n] = text; len[(*n)++] = (int)(e - text);
        text = e;
    }
}

static void field(const char *t, int title, char *out, int cap, int depth) {
    const char *b = t; while (*b == ' ') b++;
    add(out, cap, t, (int)(b - t));
    if (!*b) return;
    for (size_t i = 0; i < sizeof(k_zh) / sizeof(k_zh[0]); i++) {
        const char *key = k_zh[i][0], *z = k_zh[i][1], *arg[4]; int len[4], n;
        if (key[0] == '#') { if (!title) continue; key++; }
        if (!match(key, b, arg, len, &n)) continue;
        for (int a = 0; a < n; a++) {
            const char *p = strstr(z, "%s"); char s[256];
            if (!p) break;
            add(out, cap, z, (int)(p - z)); z = p + 2;
            snprintf(s, sizeof(s), "%.*s", len[a], arg[a]);
            if (depth < 3) field(s, 0, out, cap, depth + 1); else add(out, cap, s, (int)strlen(s));
        }
        add(out, cap, z, (int)strlen(z));
        return;
    }
    if (!depth && getenv("SR_LANGLOG")) fprintf(stderr, "lang: no translation: %s\n", b);
    add(out, cap, b, (int)strlen(b));
}

void sr_tr(const char *line, int title, char *out, int cap) {
    out[0] = 0;
    if (!sr_lang_zh()) { add(out, cap, line, (int)strlen(line)); return; }
    while (line) {
        const char *tab = strchr(line, '\t'); char f[256];
        snprintf(f, sizeof(f), "%.*s", tab ? (int)(tab - line) : (int)strlen(line), line);
        field(f, title, out, cap, 0);
        if (tab) add(out, cap, "\t", 1);
        line = tab ? tab + 1 : NULL;
    }
}

int sr_tr_w(const char *line, int title, wchar_t *out, int cap) {
    char t[1024]; sr_tr(line, title, t, sizeof(t));
    int n = (int)strlen(t), k = n;             /* a buffer may have cut the last letter in two */
    while (k > 0 && n - k < 4 && ((unsigned char)t[k - 1] & 0xC0) == 0x80) k--;
    if (k > 0) {
        const unsigned char c = (unsigned char)t[k - 1];
        const int need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        if (need > n - k + 1) t[k - 1] = 0;
    }
    n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, t, -1, out, cap);
    if (!n) n = MultiByteToWideChar(CP_ACP, 0, t, -1, out, cap);      /* not UTF-8: the PC's code page */
    if (!n) { out[0] = 0; return 0; }
    return n - 1;
}
