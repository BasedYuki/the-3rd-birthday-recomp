/* Language of the port's own menus and messages (lang.c). */
#pragma once
#include <wchar.h>
int  sr_lang_get(void);                        /* the setting: 0 auto, 1 English, 2 Chinese */
void sr_lang_set(int lang);                    /* saved in launcher.cfg */
int  sr_lang_zh(void);                         /* Chinese on screen now? */
void sr_tr(const char *line, int title, char *out, int cap);          /* an English line in the language, UTF-8 */
int  sr_tr_w(const char *line, int title, wchar_t *out, int cap);     /* the same as UTF-16; returns its length */
#define SR_UI_FACE (sr_lang_zh() ? "Microsoft YaHei UI" : "Segoe UI")
