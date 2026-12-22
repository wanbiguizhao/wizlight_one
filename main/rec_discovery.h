/*
 * rec_discovery.h — 采集服务器发现（D1：广播仅用于发现，数据走 HTTP 单播）
 *
 * 流程（resolve 只在上传任务/串口命令里调用，允许阻塞数秒）：
 *   1) NVS 缓存地址存在且 !force -> GET /api/v1/health 校验，通过直接用；
 *   2) 校验失败/无缓存/force -> UDP 广播探测（255.255.255.255:38901），
 *      服务器单播应答 offer{http_port}，源地址即服务器 IP；
 *   3) 探测 3 次退避（0.5/1/2s 收包窗口），成功写 NVS；失败返回 false。
 *
 * 探测/应答 JSON 均带 proto="wizrec" + ver=1，版本不符忽略（防误连）。
 * 手动兜底：rec_discovery_set()（串口 rec server / Web 设置）。
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_WIZREC_UDP_PORT
#define REC_DISC_UDP_PORT      CONFIG_WIZREC_UDP_PORT
#else
#define REC_DISC_UDP_PORT      38901   /* 避开 WiZ 38899/38900 */
#endif
#ifdef CONFIG_WIZREC_HTTP_PORT
#define REC_HTTP_PORT_DEFAULT  CONFIG_WIZREC_HTTP_PORT
#else
#define REC_HTTP_PORT_DEFAULT  8390
#endif
#define REC_PROTO_VER          1

typedef struct {
    uint32_t ip;        /* IPv4 网络字节序；0 = 无 */
    uint16_t port;      /* HTTP 端口（主机字节序） */
    bool     valid;     /* 有缓存/已发现地址 */
    bool     online;    /* 最近一次健康检查/上传是否成功 */
} rec_server_t;

void rec_discovery_init(void);                       /* 读 NVS 缓存 */

/* 解析出可用服务器（健康检查/广播探测，阻塞）。true = out 可用。 */
bool rec_discovery_resolve(rec_server_t *out, bool force);

/* 手动设置地址（写 NVS；online 置 false，待下次校验） */
void rec_discovery_set(uint32_t ip, uint16_t port);

/* 查询当前缓存状态（不发起网络操作） */
void rec_discovery_get(rec_server_t *out);

/* 上传结果反馈（成功 true / 失败 false），供状态展示与下次 resolve 决策 */
void rec_discovery_mark_online(bool ok);

#ifdef __cplusplus
}
#endif