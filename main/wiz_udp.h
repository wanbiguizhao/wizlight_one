#pragma once
#include <stdbool.h>
#include <stdint.h>

#define WIZ_UDP_PORT     38899
#define WIZ_CTRL_TIMEOUT 800      /* 单灯控制/查询超时 ms */
#define WIZ_STAT_TIMEOUT 400      /* 状态查询用较短超时 ms */

/* getPilot 解析出的灯状态 */
typedef struct {
    bool    online;       /* 是否成功收到响应 */
    bool    state;        /* 开关 */
    int     dimming;      /* 亮度 1..100 */
    int     temp;         /* 色温 K */
    uint8_t rgb[3];       /* 最近设置的 RGB（可能为 0） */
    int     rssi;
    char    mac[18];
} wiz_status_t;

/* 广播发现到的一盏灯 */
typedef struct {
    uint32_t ip;          /* network byte order */
    char     mac[18];
    char     name[24];
    int      rssi;
} wiz_found_t;

/* 组合下发 setPilot。只发送不等待回包（fire-and-forget），返回是否成功发出。
 * set_state/set_dim/set_temp/set_rgb 置 true 表示下发对应字段。 */
bool wiz_set_pilot(uint32_t ip, bool set_state, bool state,
                   bool set_dim, int dim, bool set_temp, int temp,
                   bool set_rgb, uint8_t r, uint8_t g, uint8_t b);

/* 查询单灯状态，成功且解析到结果返回 true */
bool wiz_get_pilot(uint32_t ip, wiz_status_t *st);

/* UDP 广播发现（registration），收集最多 max 盏，返回实际数量。
 * timeout_ms 为发现窗口（参考说明书 3s）。 */
int  wiz_discover(wiz_found_t *out, int max, int timeout_ms);
