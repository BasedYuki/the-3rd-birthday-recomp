/* The launcher's language (included by launcher.c, before the window code).
 *
 * Text on screen is UTF-8 in the source and goes to Windows as UTF-16 (the ui_* functions), so
 * Chinese shows whatever code page the PC has. The English text is the key: T() returns the
 * Chinese one when that language is on, the text itself when there is no translation. Paths stay
 * in the PC's code page as before (the .cfg files, the ANSI file functions): A8() before showing one.
 *
 * launcher.cfg language=auto (Windows' display language) | en | zh. */

#define LANG_CFG "launcher.cfg"
static int s_zh;

static const char *const k_zh[][2] = {
    /* main window */
    { "The 3rd Birthday - Launcher", "第三次生日 - 启动器" },
    { "The 3rd Birthday  -  PC port v%s", "第三次生日  -  PC 移植版 v%s" },
    { "Checking for updates...", "正在检查更新…" },
    { "Releases page", "发布页面" },
    { "Update now", "立即更新" },
    { "Play", "开始游戏" },
    { "Preparing...", "正在准备…" },
    { "Prepare game", "准备游戏" },
    { "Disc image", "光盘镜像" },
    { "Choose...", "选择…" },
    { "Graphics", "画面" },
    { "Internal resolution:", "内部分辨率：" },
    { "Auto (match the display)", "自动（匹配显示器）" },
    { "1x  (480 x 272, PSP)", "1x  (480 x 272，PSP 原始)" },
    { "60 fps (generated in-between frames)", "60 帧（生成中间帧）" },
    { "Widescreen: fill the window (wider view)", "宽屏：填满窗口（视野更宽）" },
    { "Glow effect (bloom, original)", "泛光效果（原版效果）" },
    { "FPS counter", "显示帧率" },
    { "Skip the logos and opening movie", "跳过厂商标志和开场动画" },
    { "Check for updates at start", "启动时检查更新" },
    { "Controls", "操作" },
    { "Mouse camera (click the game window)", "鼠标控制镜头（点击游戏窗口后生效）" },
    { "Mouse sensitivity:", "鼠标灵敏度：" },
    { "Invert mouse up/down", "鼠标上下反转" },
    { "Smooth WASD turning", "WASD 平滑转向" },
    { "Modern camera (over the shoulder, mouse aims)", "现代镜头（越肩视角，鼠标瞄准）" },
    { "Mouse buttons (fire / aim, or as you set them)", "启用鼠标按键（开火 / 瞄准，或自定义）" },
    { "Change buttons...", "修改按键…" },
    { "Keyboard, mouse and controller", "键盘、鼠标和手柄" },
    { "(also in the game: Esc > Controls)", "游戏内：Esc > 操作设置" },
    { "Saves  (backed up automatically before each save)", "存档（每次保存前自动备份）" },
    { "Open folder", "打开文件夹" },
    { "Back up all now", "立即全部备份" },
    { "Restore a backup...", "恢复备份…" },
    { "Unlock all extras", "解锁全部内容" },
    { "Mods  (see mods/README.md)", "模组（说明见 mods/README.md）" },
    { "Use texture packs (textures/)", "使用材质包（textures/）" },
    { "Dump textures (textures/dump/)", "导出材质（textures/dump/）" },
    { "Open mod folders", "打开模组文件夹" },
    { "Patch on / off", "补丁 开 / 关" },
    { "Art from your disc  \xC2\xB7  \xC2\xA9 2010, 2011 SQUARE ENIX  \xC2\xB7  Character design: Tetsuya Nomura",
      "图片来自你的光盘  \xC2\xB7  \xC2\xA9 2010, 2011 SQUARE ENIX  \xC2\xB7  角色设计：野村哲也" },
    /* disc image */
    { "US", "美版" },
    { "Japan / Chinese", "日版 / 汉化版" },
    { "No disc image found - choose your copy of the game (.iso).", "没有找到光盘镜像 - 请选择你的游戏镜像（.iso）。" },
    { "%s   (not a release the port knows!)", "%s   （不是支持的版本！）" },
    { "PSP disc image (*.iso)", "PSP 光盘镜像 (*.iso)" },
    { "All files", "所有文件" },
    { "Your disc image of The 3rd Birthday", "选择《第三次生日》的光盘镜像" },
    { "This does not look like The 3rd Birthday, " DISCS_TEXT ".\nUse it anyway?",
      "这似乎不是《第三次生日》的 ULUS10567（美版）或 ULJM05798（日版 / 汉化版）。\n仍然使用它吗？" },
    /* saves */
    { "(no saves yet)", "（还没有存档）" },
    { "system data", "系统数据" },
    { "install data", "安装数据" },
    { "save", "存档" },
    { "Saves", "存档" },
    { "Backed up %d save folders to memstick\\BACKUP\\<save>\\%s-manual.",
      "已备份 %d 个存档文件夹到 memstick\\BACKUP\\<存档>\\%s-manual。" },
    { "Restore", "恢复备份" },
    { "Select a save in the list first.", "请先在列表中选择一个存档。" },
    { "There are no backups of this save yet.", "这个存档还没有备份。" },
    { "Choose the backup (date-time folder) to restore", "选择要恢复的备份（以日期时间命名的文件夹）" },
    { "That folder is not a save backup (no PARAM.SFO).", "这个文件夹不是存档备份（没有 PARAM.SFO）。" },
    { "Replace the save %s with the backup\n%s ?\n\nThe current save is backed up first.",
      "要把存档 %s 替换为以下备份吗？\n%s\n\n会先备份当前存档。" },
    { "Restored.", "已恢复。" },
    { "The unlock data is for the US release (ULUS10567) only; your disc image is another one.",
      "解锁数据只适用于美版（ULUS10567），你的光盘镜像是其他版本。" },
    { "The unlock data (unlocks\\ULUS10567SYSDATA) is not next to the launcher.",
      "启动器旁边没有找到解锁数据（unlocks\\ULUS10567SYSDATA）。" },
    { "Unlock every costume, weapon, DNA board and the cheat codes?\n\n"
      "This replaces the system data (your settings in the game's Config go back to\n"
      "defaults). Your game saves and progress are kept, and the current system data\n"
      "is backed up first.",
      "要解锁全部服装、武器、DNA 板和作弊码吗？\n\n"
      "这会替换系统数据（游戏内 Config 的设置会恢复默认）。\n"
      "游戏存档和进度会保留，并且会先备份当前的系统数据。" },
    { "Done. Start the game and load your save: the briefing menu announces the unlocks.",
      "完成。启动游戏并读取存档，简报菜单会提示已解锁的内容。" },
    /* patches */
    { "(no patches in patches/)", "（patches/ 中没有补丁）" },
    { "[on ]", "[开]" },
    { "[off]", "[关]" },
    /* prepare, play */
    { "Could not start the kit (kit\\python\\python.exe).", "无法启动准备工具（kit\\python\\python.exe）。" },
    { "The kit folder is missing next to the launcher.", "启动器旁边缺少 kit 文件夹。" },
    { "The game is built once from your disc image, on this PC (about 3-10 minutes,\n"
      "depending on the processor). Nothing is downloaded.\n\nStart now?",
      "需要用你的光盘镜像在这台电脑上生成一次游戏程序（约 3-10 分钟，取决于处理器）。\n"
      "不会下载任何内容。\n\n现在开始吗？" },
    { "Preparing the game: %s", "正在准备游戏：%s" },
    { "Reading the game program from your disc image", "从光盘镜像读取游戏程序" },
    { "Translating the game program", "转换游戏程序" },
    { "Translating the game program to C", "把游戏程序转换为 C 代码" },
    { "Compiling the game (%d/%d)", "编译游戏（%d/%d）" },
    { "Linking game.dll", "链接 game.dll" },
    { "Finishing", "收尾" },
    { "The game is ready. Press Play.", "游戏已准备好，点击“开始游戏”。" },
    { "Preparing the game failed - see the message.", "准备游戏失败 - 请查看提示。" },
    { "Preparing the game failed.\n\n%s", "准备游戏失败。\n\n%s" },
    { "(no details)", "（没有详细信息）" },
    { "The game is still being prepared. Stop and close?", "游戏还在准备中。要停止并关闭吗？" },
    { "The 3rd Birthday", "第三次生日" },
    { "Could not start " GAME_EXE " (is it next to the launcher?).", "无法启动 " GAME_EXE "（它在启动器旁边吗？）。" },
    /* updates */
    { "Update", "更新" },
    { "Update available: %s  (you have v%s)", "有新版本：%s（当前 v%s）" },
    { "Update available: %s  (you have v%s) - see the Releases page", "有新版本：%s（当前 v%s）- 请打开发布页面" },
    { "You have the latest version.", "已是最新版本。" },
    { "Could not check for updates (offline?).", "无法检查更新（未联网？）。" },
    { "Update check is off.", "已关闭更新检查。" },
    { "Updated from v%s to v%s.", "已从 v%s 更新到 v%s。" },
    { "Updated from v%s to v%s. Press Prepare game once.", "已从 v%s 更新到 v%s，请点一次“准备游戏”。" },
    { "The update is being installed, it takes a few seconds.", "正在安装更新，需要几秒钟。" },
    { "The update is still downloading. Stop it and close?", "更新还在下载。要停止并关闭吗？" },
    { "Download %s (%.0f MB) from GitHub and install it in this folder?\n\n"
      "Your saves, settings, texture packs and patches stay as they are.\n"
      "The launcher restarts when it is done.",
      "要从 GitHub 下载 %s（%.0f MB）并安装到这个文件夹吗？\n\n"
      "存档、设置、材质包和补丁都会保持不变。\n完成后启动器会重新启动。" },
    { "Downloading the update...", "正在下载更新…" },
    { "Downloading %s: %d%%", "正在下载 %s：%d%%" },
    { "Unpacking the update...", "正在解压更新…" },
    { "Installing the update...", "正在安装更新…" },
    { "The update is installed. Start the launcher again.", "更新已安装，请重新打开启动器。" },
    { "The update failed: %s", "更新失败：%s" },
    { "The update failed - see the message.", "更新失败 - 请查看提示。" },
    { "The update didn't finish.\n\n%s", "更新没有完成。\n\n%s" },
    { "The download answered with HTTP %s.", "下载服务器返回 HTTP %s。" },     /* update_thread looks for "HTTP 404" */
    { "Could not reach GitHub%s.", "无法连接 GitHub%s。" },
    { " (offline?)", "（未联网？）" },
    { "Could not open the download%s.", "无法打开下载的文件%s。" },
    { "Could not read the download%s.", "无法读取下载的文件%s。" },
    { "The download is not a zip file%s.", "下载的文件不是 zip%s。" },
    { "The download has a bad file name (%s).", "下载的压缩包中有异常的文件名（%s）。" },
    { "The download is damaged (%s).", "下载的文件已损坏（%s）。" },
    { "The download is damaged%s.", "下载的文件已损坏%s。" },
    { "The download is empty%s.", "下载的压缩包是空的%s。" },
    { "Could not write %s.", "无法写入 %s。" },
    { "Nothing to install%s.", "没有可安装的内容%s。" },
    { "%s is in use. Close the game and try again.", "%s 正在使用中。请关闭游戏后重试。" },
    { "Can't replace %s (no permission to write in this folder?).", "无法替换 %s（没有写入这个文件夹的权限？）。" },
    { "Could not move the old launcher aside%s.", "无法移开旧的启动器%s。" },
    { "Could not install %s. Download the update from the Releases page instead.", "无法安装 %s。请改为从发布页面下载更新。" },
    { "Can't write in this folder. Move the game folder somewhere you can write (like Documents), "
      "or download the update from the Releases page%s.",
      "无法写入这个文件夹。请把游戏文件夹移到可以写入的位置（例如“文档”），或从发布页面下载更新%s。" },
    { "The download stopped%s. Try again.", "下载中断%s，请重试。" },
    { "Could not write the download%s (disk full?).", "无法写入下载的文件%s（磁盘已满？）。" },
    { "The download was cut short%s. Try again.", "下载不完整%s，请重试。" },
    { "Could not start the download%s.", "无法开始下载%s。" },
    /* Change buttons */
    { "Change buttons", "修改按键" },
    { "Action", "动作" }, { "Key", "按键" }, { "Controller", "手柄" },
    { "Cross", "× 键" }, { "Circle", "○ 键" }, { "Square", "□ 键" }, { "Triangle", "△ 键" },
    { "L (aim)", "L（瞄准）" }, { "R (fire)", "R（开火）" },
    { "Start", "Start 键" }, { "Select", "Select 键" },
    { "D-pad up", "方向键 上" }, { "D-pad down", "方向键 下" }, { "D-pad left", "方向键 左" }, { "D-pad right", "方向键 右" },
    { "Move forward", "向前移动" }, { "Move back", "向后移动" }, { "Move left", "向左移动" }, { "Move right", "向右移动" },
    { "Camera up", "镜头向上" }, { "Camera down", "镜头向下" }, { "Camera left", "镜头向左" }, { "Camera right", "镜头向右" },
    { "Camera behind Aya", "镜头转到角色背后" },
    { "Save bug report", "保存错误报告" },
    { "(none)", "（无）" },
    { "LS click", "按下左摇杆" }, { "RS click", "按下右摇杆" },
    { "Share / Capture", "分享 / 截图" }, { "Touchpad", "触摸板" },
    { "Paddle 1", "背键 1" }, { "Paddle 2", "背键 2" }, { "Paddle 3", "背键 3" }, { "Paddle 4", "背键 4" },
    { "Mouse Left", "鼠标左键" }, { "Mouse Right", "鼠标右键" }, { "Mouse Middle", "鼠标中键" },
    { "Mouse 4", "鼠标侧键 4" }, { "Mouse 5", "鼠标侧键 5" },
    { "Set key 1", "设置按键 1" }, { "Set key 2", "设置按键 2" }, { "Clear", "清除" }, { "Controller:", "手柄：" },
    { "Select an action, then Set key and press a key or click a mouse button (or double-click the action).",
      "选择一个动作，点“设置按键”，再按键盘按键或点击鼠标按键（也可以双击动作）。" },
    { "Mouse buttons work while the mouse is captured in the game (click the game window). "
      "The sticks stay: left = move, right = camera.",
      "鼠标按键在游戏锁定鼠标后才有效（点击游戏窗口）。摇杆固定：左摇杆移动，右摇杆控制镜头。" },
    { "Reset to defaults", "恢复默认" }, { "Save", "保存" }, { "Cancel", "取消" },
    { "Cancelled.", "已取消。" },
    { "That key can't be used - press another one (Esc cancels).", "这个按键不能使用 - 请按其他键（Esc 取消）。" },
    { "Select an action in the list first.", "请先在列表中选择一个动作。" },
    { "Press a key or click a mouse button for it...   (Esc cancels)", "请按键盘按键或点击鼠标按键…（Esc 取消）" },
    { "Defaults restored - Save to keep them.", "已恢复默认 - 点“保存”生效。" },
};

static const char *T(const char *en) {
    if (s_zh && en) for (size_t i = 0; i < sizeof(k_zh) / sizeof(k_zh[0]); i++) if (!strcmp(en, k_zh[i][0])) return k_zh[i][1];
    return en;
}

/* 0 auto, 1 English, 2 Chinese */
static int lang_get(void) {
    char v[16];
    if (!cfg_read(LANG_CFG, "language", v, sizeof(v))) return 0;
    return !_stricmp(v, "en") ? 1 : !_stricmp(v, "zh") ? 2 : 0;
}
static void lang_load(void) {
    const int l = lang_get();
    s_zh = l == 2 || (l == 0 && PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE);
}

static wchar_t *ui_w(const char *utf8) {       /* T() as UTF-16; free() it */
    const char *t = T(utf8 ? utf8 : "");
    const int n = MultiByteToWideChar(CP_UTF8, 0, t, -1, NULL, 0);
    wchar_t *w = (wchar_t *)calloc((size_t)n + 1, sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, t, -1, w, n);
    return w;
}
/* text in the PC's code page (a path, Python's output) as UTF-8; one of 8 buffers, for a snprintf */
static const char *A8(const char *acp) {
    static char buf[8][8192]; static volatile LONG next;
    char *out = buf[(unsigned)InterlockedIncrement(&next) & 7];
    const int n = MultiByteToWideChar(CP_ACP, 0, acp, -1, NULL, 0);
    wchar_t *w = (wchar_t *)calloc((size_t)n + 1, sizeof(wchar_t));
    out[0] = 0;
    if (w) { MultiByteToWideChar(CP_ACP, 0, acp, -1, w, n);
             if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, sizeof(buf[0]), NULL, NULL)) out[0] = 0; }
    free(w);
    return out;
}

/* The Win32 calls that show text: translated, then UTF-16. */
static void ui_set(HWND h, const char *t) { wchar_t *w = ui_w(t); SetWindowTextW(h, w); free(w); }
static int ui_box(HWND h, const char *t, const char *title, UINT flags) {
    wchar_t *a = ui_w(t), *b = ui_w(title); const int r = MessageBoxW(h, a, b, flags); free(a); free(b); return r;
}
static LRESULT ui_add(HWND h, UINT msg, const char *t) {   /* LB_ADDSTRING / CB_ADDSTRING */
    wchar_t *w = ui_w(t); const LRESULT r = SendMessageW(h, msg, 0, (LPARAM)w); free(w); return r;
}
static HWND ui_create(DWORD ex, const char *cls, const char *t, DWORD style, int x, int y, int w, int h, HWND parent, int id) {
    wchar_t *a = ui_w(cls), *b = ui_w(t);
    HWND r = CreateWindowExW(ex, a, b, style, x, y, w, h, parent, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    free(a); free(b); return r;
}
static int ui_text_width(HDC dc, const char *t) {
    SIZE sz = { 0, 0 }; wchar_t *w = ui_w(t); GetTextExtentPoint32W(dc, w, (int)wcslen(w), &sz); free(w); return sz.cx;
}
static void ui_text(HDC dc, int x, int y, const char *t) { wchar_t *w = ui_w(t); TextOutW(dc, x, y, w, (int)wcslen(w)); free(w); }
#define UI_FACE (s_zh ? "Microsoft YaHei UI" : "Segoe UI")
