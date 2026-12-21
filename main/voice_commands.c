/*
 * voice_commands.c — 动态生成 MultiNet 指令表（参考说明书 §6）
 *   全局 7 条 + 每房间 9 条。mn6_cn 是拼音 BPE 模型，指令串必须用汉语拼音；
 *   房间名先做「中文→拼音」字典映射，纯 ASCII（拼音/英文）则原样小写。
 */
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_speech_commands.h"
#include "light_mgr.h"
#include "voice_commands.h"

static const char *TAG = "VOICE";

#define VC_MAX_CMDS 80

/* 预设索引，须与 light_mgr.c 里 s_presets 顺序一致 */
#define PRESET_DAYLIGHT 0
#define PRESET_WHITE    1
#define PRESET_NIGHT    4

/* 中文房间名 → 拼音（语音识别用） */
static const struct { const char *cn; const char *py; } s_room_py[] = {
    { "客厅",    "ke ting" },
    { "餐厅",    "can ting" },
    { "卧室",    "wo shi" },
    { "主卧",    "zhu wo" },
    { "次卧",    "ci wo" },
    { "走廊",    "zou lang" },
    { "全屋",    "quan wu" },
};

/* 全局（无房间）7 条 */
static const struct { const char *ph; light_action_t act; } s_global[] = {
    { "da kai deng",       LIGHT_ACT_ON },
    { "guan bi deng",      LIGHT_ACT_OFF },
    { "kai deng",       LIGHT_ACT_ON },
    { "guan deng",    LIGHT_ACT_OFF },
    { "guan diao deng",    LIGHT_ACT_OFF },
    { "quan bu kai deng",  LIGHT_ACT_ON },
    { "quan bu guan deng", LIGHT_ACT_OFF },
    { "ba deng tiao liang", LIGHT_ACT_DIM_UP },
    { "ba deng tiao an",   LIGHT_ACT_DIM_DOWN },
};

/* 全局指令只作用于这些房间（按 light_mgr 配置的房间名匹配） */
static const char *const s_global_rooms[] = { "ke ting", "can ting", NULL };

/* 每房间 9 条，%s 为房间拼音 */
static const struct { const char *fmt; light_action_t act; int arg; } s_room_cmds[] = {
    { "da kai %s de deng",                    LIGHT_ACT_ON,        0 },
    { "guan bi %s de deng",                   LIGHT_ACT_OFF,       0 },
    { "guan diao %s de deng",                 LIGHT_ACT_OFF,       0 },
    { "da kai %s deng",                    LIGHT_ACT_ON,        0 },
    { "guan bi %s deng",                   LIGHT_ACT_OFF,       0 },
    { "guan diao %s deng",                 LIGHT_ACT_OFF,       0 },
    { "%s de deng bian cheng ri guang deng",  LIGHT_ACT_PRESET,    PRESET_DAYLIGHT },
    { "%s de deng bian cheng ye deng",        LIGHT_ACT_PRESET,    PRESET_NIGHT },
    { "%s de deng tiao cheng bai guang",      LIGHT_ACT_PRESET,    PRESET_WHITE },
        { "%s deng bian cheng ri guang deng",  LIGHT_ACT_PRESET,    PRESET_DAYLIGHT },
    { "%s  deng bian cheng ye deng",        LIGHT_ACT_PRESET,    PRESET_NIGHT },
    { "%s  deng tiao cheng bai guang",      LIGHT_ACT_PRESET,    PRESET_WHITE },
    { "ba %s de deng tiao liang",             LIGHT_ACT_DIM_UP,    0 },
    { "ba %s de deng tiao an",                LIGHT_ACT_DIM_DOWN,  0 },
    { "%s de deng tiao liang",             LIGHT_ACT_DIM_UP,    0 },
    { "%s de deng tiao an",                LIGHT_ACT_DIM_DOWN,  0 },    
        { "%s  deng tiao liang",             LIGHT_ACT_DIM_UP,    0 },
    { "%s  deng tiao an",                LIGHT_ACT_DIM_DOWN,  0 },  
};

static vc_entry_t s_entries[VC_MAX_CMDS];
static int        s_entry_n = 0;

/* 房间名 → 拼音；未命中且非 ASCII 返回 false */
static bool room_to_pinyin(const char *room, char *out, size_t n)
{
    if (!room || room[0] == '\0') { out[0] = '\0'; return true; }

    for (size_t i = 0; i < sizeof(s_room_py) / sizeof(s_room_py[0]); i++) {
        if (strcmp(s_room_py[i].cn, room) == 0) {
            snprintf(out, n, "%s", s_room_py[i].py);
            return true;
        }
    }
    bool ascii = true;
    for (const char *p = room; *p; p++)
        if (!isascii((unsigned char)*p)) { ascii = false; break; }
    if (ascii) {
        snprintf(out, n, "%s", room);
        for (char *q = out; *q; q++) *q = (char)tolower((unsigned char)*q);
        return true;
    }
    return false;
}

bool vc_rebuild(esp_mn_iface_t *multinet, model_iface_data_t *mn_data,
                const light_cfg_t *lights, int count)
{
    s_entry_n = 0;
    esp_mn_commands_alloc(multinet, mn_data);

    int next_id = 1;
    char phrase[96];

    /* 全局 7 条 */
    for (size_t i = 0; i < sizeof(s_global) / sizeof(s_global[0]); i++) {
        if (s_entry_n >= VC_MAX_CMDS) break;
        if (esp_mn_commands_add(next_id, s_global[i].ph) != ESP_OK) continue;
        vc_entry_t *e = &s_entries[s_entry_n++];
        e->id = next_id; e->room[0] = '\0';
        e->act = s_global[i].act; e->arg = 0;
        next_id++;
    }

    /* 去重房间名 */
    char rooms[MAX_LIGHTS][LIGHT_ROOM_MAX];
    int  rn = 0;
    for (int i = 0; i < count; i++) {
        if (!lights[i].room[0]) continue;
        int dup = 0;
        for (int j = 0; j < rn; j++)
            if (strcmp(rooms[j], lights[i].room) == 0) { dup = 1; break; }
        if (!dup && rn < MAX_LIGHTS)
            strncpy(rooms[rn++], lights[i].room, LIGHT_ROOM_MAX - 1);
    }

    /* 每房间 9 条 */
    for (int r = 0; r < rn; r++) {
        char py[LIGHT_ROOM_MAX];
        if (!room_to_pinyin(rooms[r], py, sizeof(py)) || py[0] == '\0') {
            ESP_LOGW(TAG, "room '%s' 无拼音映射，跳过其语音指令", rooms[r]);
            continue;
        }
        for (size_t c = 0; c < sizeof(s_room_cmds) / sizeof(s_room_cmds[0]); c++) {
            if (s_entry_n >= VC_MAX_CMDS) break;
            snprintf(phrase, sizeof(phrase), s_room_cmds[c].fmt, py);
            if (esp_mn_commands_add(next_id, phrase) != ESP_OK) continue;
            vc_entry_t *e = &s_entries[s_entry_n++];
            e->id = next_id;
            strncpy(e->room, rooms[r], LIGHT_ROOM_MAX - 1);
            e->room[LIGHT_ROOM_MAX - 1] = '\0';
            e->act = s_room_cmds[c].act;
            e->arg = s_room_cmds[c].arg;
            next_id++;
        }
    }

    esp_mn_error_t *err = esp_mn_commands_update();
    if (err) {
        ESP_LOGE(TAG, "esp_mn_commands_update rejected %d phrase(s); recognition disabled", err->num);
        s_entry_n = 0;
        return false;
    }
    ESP_LOGI(TAG, "voice: %d command(s) registered (rooms=%d)", s_entry_n, rn);
    esp_mn_active_commands_print();
    return true;
}

const char *const *vc_global_rooms(void)
{
    return s_global_rooms;
}

bool vc_map(int id, vc_entry_t *out)
{
    for (int i = 0; i < s_entry_n; i++)
        if (s_entries[i].id == id) { *out = s_entries[i]; return true; }
    return false;
}
