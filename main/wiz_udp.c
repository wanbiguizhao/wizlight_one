/*
 * wiz_udp.c — WiZ 灯局域网 UDP 本地控制（端口 38899）
 *   setPilot   : 组合下发 state/dimming/temp/rgb
 *   getPilot   : 查询单灯状态
 *   registration: UDP 广播发现（SO_BROADCAST）
 * 全部走 lwip UDP socket，每次操作独立建 socket，避免多任务并发互踩。
 */
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/ip_addr.h"
#include "cJSON.h"
#include "wiz_udp.h"

static const char *TAG = "WIZ_UDP";

/* 只发送，不等待回包（控制路径用，快） */
static bool udp_send_only(uint32_t ip, const char *json)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return false;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(WIZ_UDP_PORT);
    dst.sin_addr.s_addr = ip;

    int n = sendto(fd, json, strlen(json), 0, (struct sockaddr *)&dst, sizeof(dst));
    close(fd);
    return n >= 0;
}

/* 发送并等待一次回包（查询路径用），成功返回收包字节数 */
static int udp_talk(uint32_t ip, const char *json, char *resp, int resp_cap, int timeout_ms)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;

    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(WIZ_UDP_PORT);
    dst.sin_addr.s_addr = ip;

    int n = sendto(fd, json, strlen(json), 0, (struct sockaddr *)&dst, sizeof(dst));
    int got = -1;
    if (n >= 0) {
        got = recvfrom(fd, resp, resp_cap - 1, 0, NULL, NULL);
        if (got > 0) resp[got] = 0;
    }
    close(fd);
    return got;
}

bool wiz_set_pilot(uint32_t ip, bool set_state, bool state,
                   bool set_dim, int dim, bool set_temp, int temp,
                   bool set_rgb, uint8_t r, uint8_t g, uint8_t b)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "method", "setPilot");
    cJSON *params = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "params", params);
    cJSON_AddNumberToObject(root, "id", 1);

    if (set_state)  cJSON_AddBoolToObject(params, "state", state);
    if (set_dim)    cJSON_AddNumberToObject(params, "dimming", dim);
    if (set_temp)   cJSON_AddNumberToObject(params, "temp", temp);
    if (set_rgb) {
        cJSON_AddNumberToObject(params, "r", r);
        cJSON_AddNumberToObject(params, "g", g);
        cJSON_AddNumberToObject(params, "b", b);
    }

    char *str = cJSON_PrintUnformatted(root);
    bool ok = false;
    if (str) {
        ok = udp_send_only(ip, str);
        cJSON_free(str);
    }
    cJSON_Delete(root);
    return ok;
}

bool wiz_get_pilot(uint32_t ip, wiz_status_t *st)
{
    memset(st, 0, sizeof(*st));
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "method", "getPilot");
    cJSON_AddItemToObject(root, "params", cJSON_CreateObject());
    cJSON_AddNumberToObject(root, "id", 1);

    char *str = cJSON_PrintUnformatted(root);
    char  resp[512];
    int   got = -1;
    if (str) {
        got = udp_talk(ip, str, resp, sizeof(resp), WIZ_CTRL_TIMEOUT);
        cJSON_free(str);
    }
    cJSON_Delete(root);
    if (got <= 0) return false;

    cJSON *r = cJSON_Parse(resp);
    if (!r) return false;
    cJSON *result = cJSON_GetObjectItemCaseSensitive(r, "result");
    bool ok = false;
    if (result) {
        st->online = true;
        cJSON *item;

        item = cJSON_GetObjectItemCaseSensitive(result, "state");
        if (item && cJSON_IsBool(item)) st->state = cJSON_IsTrue(item);

        item = cJSON_GetObjectItemCaseSensitive(result, "dimming");
        if (item && cJSON_IsNumber(item)) st->dimming = item->valueint;

        item = cJSON_GetObjectItemCaseSensitive(result, "temp");
        if (item && cJSON_IsNumber(item)) st->temp = item->valueint;

        item = cJSON_GetObjectItemCaseSensitive(result, "r");
        if (item && cJSON_IsNumber(item)) st->rgb[0] = item->valueint;
        item = cJSON_GetObjectItemCaseSensitive(result, "g");
        if (item && cJSON_IsNumber(item)) st->rgb[1] = item->valueint;
        item = cJSON_GetObjectItemCaseSensitive(result, "b");
        if (item && cJSON_IsNumber(item)) st->rgb[2] = item->valueint;

        item = cJSON_GetObjectItemCaseSensitive(result, "rssi");
        if (item && cJSON_IsNumber(item)) st->rssi = item->valueint;

        item = cJSON_GetObjectItemCaseSensitive(result, "mac");
        if (item && cJSON_IsString(item)) strncpy(st->mac, item->valuestring, sizeof(st->mac) - 1);
        ok = true;
    }
    cJSON_Delete(r);
    return ok;
}

int wiz_discover(wiz_found_t *out, int max, int timeout_ms)
{
    if (max <= 0) return 0;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return 0;

    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* registration 广播（WiZ 官方发现协议） */
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "method", "registration");
    cJSON *params = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "params", params);
    cJSON_AddStringToObject(params, "phoneMac", "FFEEDDCCBBAA");
    cJSON_AddBoolToObject(params, "register", false);
    cJSON_AddStringToObject(params, "phoneIp", "192.168.4.1");
    cJSON_AddStringToObject(params, "id", "1");

    char *str = cJSON_PrintUnformatted(root);
    if (str) {
        struct sockaddr_in bcast;
        memset(&bcast, 0, sizeof(bcast));
        bcast.sin_family      = AF_INET;
        bcast.sin_port        = htons(WIZ_UDP_PORT);
        bcast.sin_addr.s_addr = INADDR_BROADCAST;
        sendto(fd, str, strlen(str), 0, (struct sockaddr *)&bcast, sizeof(bcast));
        cJSON_free(str);
    }
    cJSON_Delete(root);

    int  count = 0;
    char buf[512];
    while (count < max) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) break;                 /* 超时收满一轮即结束窗口 */
        buf[n] = 0;

        cJSON *r = cJSON_Parse(buf);
        if (!r) continue;
        cJSON *result = cJSON_GetObjectItemCaseSensitive(r, "result");

        uint32_t src_ip = from.sin_addr.s_addr;
        int dup = 0;
        for (int i = 0; i < count; i++) if (out[i].ip == src_ip) { dup = 1; break; }
        if (dup) { cJSON_Delete(r); continue; }

        out[count].ip    = src_ip;
        out[count].mac[0] = 0;
        out[count].name[0] = 0;
        out[count].rssi   = 0;
        if (result) {
            cJSON *item;
            item = cJSON_GetObjectItemCaseSensitive(result, "mac");
            if (item && cJSON_IsString(item)) strncpy(out[count].mac, item->valuestring, sizeof(out[count].mac) - 1);
            item = cJSON_GetObjectItemCaseSensitive(result, "name");
            if (item && cJSON_IsString(item)) strncpy(out[count].name, item->valuestring, sizeof(out[count].name) - 1);
            item = cJSON_GetObjectItemCaseSensitive(result, "rssi");
            if (item && cJSON_IsNumber(item)) out[count].rssi = item->valueint;
        }
        count++;
        cJSON_Delete(r);
    }
    close(fd);
    ESP_LOGI(TAG, "discover found %d light(s)", count);
    return count;
}
