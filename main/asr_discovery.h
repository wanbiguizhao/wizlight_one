/*
 * asr_discovery.h — 局域网 ASR 主机发现（UDP 广播探测 + NVS 缓存 + 健康检查）
 *
 * 与录音采集服务器（rec_discovery，proto=wizrec）相互独立：
 *   独立 proto 名 / 独立 UDP 端口 / 独立 NVS key，两套服务器可同机部署互不干扰。
 *
 * 流程（resolve 只在识别任务/串口命令里调用，允许阻塞数秒）：
 *   1) NVS 缓存地址存在且 !force -> GET /api/v1/asr/health 校验，通过直接用；
 *   2) 校验失败/无缓存/force -> UDP 广播探测（255.255.255.255:38902），
 *      服务器单播应答 offer{http_port}，源地址即服务器 IP；
 *   3) 探测 3 次退避（0.5/1/2s 收包窗口），成功写 NVS；失败返回 false。
 *
 * 探测/应答 JSON 均带 proto="wizasr" + ver=1，版本不符忽略（防误连）。
 * 手动兜底：asr_discovery_set()（串口 asr server / Web 设置预留）。
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_WIZASR_UDP_PORT
#define ASR_DISC_UDP_PORT      CONFIG_WIZASR_UDP_PORT
#else
#define ASR_DISC_UDP_PORT      38902   /* 避开 WiZ 38899/38900 与采集 38901 */
#endif
#ifdef CONFIG_WIZASR_HTTP_PORT
#define ASR_HTTP_PORT_DEFAULT  CONFIG_WIZASR_HTTP_PORT
#else
#define ASR_HTTP_PORT_DEFAULT  8391
#endif
#define ASR_PROTO_VER          1

typedef struct {
    uint32_t ip;        /* IPv4 网络字节序；0 = 无 */
    uint16_t port;      /* HTTP 端口（主机字节序） */
    bool     valid;     /* 有缓存/已发现地址 */
    bool     online;    /* 最近一次健康检查/识别是否成功 */
} asr_server_t;

void asr_discovery_init(void);                       /* 读 NVS 缓存 */

/* 解析出可用服务器（健康检查/广播探测，阻塞）。true = out 可用。 */
bool asr_discovery_resolve(asr_server_t *out, bool force);

/* 手动设置地址（写 NVS；online 置 false，待下次校验） */
void asr_discovery_set(uint32_t ip, uint16_t port);

/* 查询当前缓存状态（不发起网络操作） */
void asr_discovery_get(asr_server_t *out);

/* 上传/识别结果反馈（成功 true / 失败 false），供状态展示与下次 resolve 决策 */
void asr_discovery_mark_online(bool ok);

#ifdef __cplusplus
}
#endif
