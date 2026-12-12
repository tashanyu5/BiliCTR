/* settings: 用户设置的 SD 卡持久化
 *   - 整数设置保存在 sdmc:/3ds/3danmu/settings.txt
 *   - BiliCTR 字符串配置(如 relay_url)保存在 sdmc:/3ds/BiliCTR/config.ini
 */
#ifndef APP_3DANMU_SETTINGS_H
#define APP_3DANMU_SETTINGS_H

#include <stddef.h>

void settings_init(void);                       /* 开机读一次 */
int  settings_get(const char *key, int def);    /* 没有该项则返回 def */
void settings_set(const char *key, int val);          /* 更新并立即落盘 */
void settings_set_deferred(const char *key, int val); /* 仅更新内存,避免播放中卡 SD 卡 I/O */
void settings_flush(void);                            /* 将待写变更统一落盘到 SD 卡 */

void settings_get_str(const char *key, char *out, size_t outlen);
void settings_set_str(const char *key, const char *val);

#endif
