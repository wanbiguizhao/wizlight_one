/*
 * test_rec_capture.c — rec_capture 纯逻辑 host 单元测试（不上硬件）。
 *
 * 编译：run_host_tests.sh（WSL/Linux gcc，stub 头替换 ESP-IDF 依赖，
 *       被测 main/rec_capture.c 原样编译，一行不改）。
 *
 * 覆盖（对应 docs/voice-upload-requirements.md FR-1/FR-6）：
 *   - WAV 44 字节头逐字段正确性（与服务器 validate() 契约一致）
 *   - clip_id 格式：<mac后6位>_<boot4位>_<seq4位>，seq 单调递增
 *   - pre-roll 环形缓冲：奇数块回绕、超大块只留尾部、时间序拷贝
 *   - 能量 VAD：>=250ms 语音 + 800ms 静音自动收段；pre-roll 不参与判停
 *   - 10s 硬上限截断（truncated）；5s 无语音丢弃；<250ms 语音丢弃
 *   - finish 强制收段 / 连续 begin 先收上一段 / 关闭开关立即收段
 *   - policy=recognized 过滤；mark 预标注透传；submit 超长钳位
 *   - 统计计数一致性；heap 存活块数（无泄漏）
 *   - --dump-dir：导出真实 WAV fixture，供 Python 契约测试喂给服务器 validate
 *
 * 注意：模块状态为进程内全局（与固件一致），用例按编号顺序执行、
 *       共享 seq/统计计数，断言用累计值。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "rec_capture.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs.h"

#define PRE_N   (REC_PRE_ROLL_MS * REC_SAMPLE_RATE / 1000)   /* 5120 */
#define MAX_N   (REC_MAX_MS * REC_SAMPLE_RATE / 1000)        /* 160000 */
#define HDR     44

/* ---------- 迷你断言框架 ---------- */
static int g_checks, g_fails;
#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); \
    } \
} while (0)
#define RUN(fn) do { printf("[TEST] %s\n", #fn); fn(); } while (0)

/* ---------- sink 捕获 ---------- */
#define MAXC 16
static rec_clip_t *g_clips[MAXC];
static int g_n;
static void test_sink(rec_clip_t *c)
{
    if (g_n < MAXC) g_clips[g_n++] = c;
    else rec_clip_free(c);
}
static rec_clip_t *take(void)
{
    if (!g_n) return NULL;
    rec_clip_t *c = g_clips[0];
    memmove(g_clips, g_clips + 1, (--g_n) * sizeof(g_clips[0]));
    return c;
}
/* 只看队首，不取出（用于收段后、mark 前核对默认标签）。 */
static rec_clip_t *peek(void)
{
    return g_n ? g_clips[0] : NULL;
}

/* ---------- 信号与断言辅助 ---------- */
static void tone(int16_t *p, int n)
{
    for (int i = 0; i < n; i++)
        p[i] = (int16_t)(12000.0 * sin(2.0 * 3.14159265358979 * 440.0 * i / 16000.0));
}
static void tap_tone_ms(int ms)
{
    int16_t f[160];
    tone(f, 160);
    for (int i = 0; i < ms / 10; i++) rec_capture_tap(f, 160);
}
static void tap_silence_ms(int ms)
{
    int16_t z[160] = {0};
    for (int i = 0; i < ms / 10; i++) rec_capture_tap(z, 160);
}

static unsigned g_expect_seq;   /* 与固件 s_seq 同步的期望序号 */
static void check_id(const rec_clip_t *c)
{
    char want[32];
    snprintf(want, sizeof(want), "ddeeff_0001_%04u", g_expect_seq++);
    CHECK(strcmp(c->clip_id, want) == 0, "clip_id=%s want=%s", c->clip_id, want);
}

static void check_wav(const rec_clip_t *c, uint32_t pcm_bytes)
{
    const uint8_t *p = (const uint8_t *)c->wav;
    uint32_t riff, sr, br, fmt_len, ds;
    uint16_t fmt, ch, bits, align;
    memcpy(&riff, p + 4, 4);   memcpy(&fmt_len, p + 16, 4);
    memcpy(&fmt, p + 20, 2);   memcpy(&ch, p + 22, 2);
    memcpy(&sr, p + 24, 4);    memcpy(&br, p + 28, 4);
    memcpy(&align, p + 32, 2); memcpy(&bits, p + 34, 2);
    memcpy(&ds, p + 40, 4);
    CHECK(memcmp(p, "RIFF", 4) == 0, "RIFF magic");
    CHECK(riff == 36 + pcm_bytes, "riff size %u want %u", riff, 36 + pcm_bytes);
    CHECK(memcmp(p + 8, "WAVEfmt ", 8) == 0, "WAVEfmt magic");
    CHECK(fmt_len == 16 && fmt == 1, "fmt chunk");
    CHECK(ch == 1 && sr == 16000 && bits == 16, "ch/sr/bits = %u/%u/%u", ch, sr, bits);
    CHECK(br == 32000 && align == 2, "byte_rate/align");
    CHECK(memcmp(p + 36, "data", 4) == 0 && ds == pcm_bytes, "data chunk");
    CHECK(c->bytes == HDR + pcm_bytes, "clip bytes");
}

static rec_label_t make_label(int recognized)
{
    rec_label_t lb;
    memset(&lb, 0, sizeof(lb));
    lb.recognized = recognized;
    lb.cmd_id = lb.action = lb.room_id = lb.action_id = lb.param_id = -1;
    return lb;
}

/* ---------- 用例（按序执行，共享全局状态） ---------- */

static void t01_init_defaults(void)
{
    host_nvs_reset();
    CHECK(rec_capture_init("espsr") == ESP_OK, "init");
    rec_cfg_t cfg;
    rec_capture_get_cfg(&cfg);
    CHECK(cfg.magic == REC_CFG_MAGIC, "cfg magic");
    CHECK(cfg.enable, "Kconfig 默认 enable");
    CHECK(cfg.policy == REC_POLICY_ALL, "默认 policy=all");
    CHECK(!rec_capture_active(), "初始未截取");
    size_t len = 0;
    const uint32_t *boot = host_nvs_find("store", "recboot", &len);
    CHECK(boot && len == 4 && *boot == 1, "boot 计数首次开机应为 1");
    rec_capture_set_sink(test_sink);
}

static void t02_submit_wav_id_label(void)
{
    static int16_t pcm[1600];                    /* 100 ms */
    tone(pcm, 1600);
    rec_label_t lb = make_label(1);
    strcpy(lb.room, "ke ting");
    lb.action = 0; lb.cmd_id = 12;
    rec_capture_submit(pcm, 1600, "vad", &lb);
    rec_clip_t *c = take();
    CHECK(c != NULL, "submit 应出段");
    if (!c) return;
    check_wav(c, 3200);
    CHECK(memcmp((uint8_t *)c->wav + HDR, pcm, 3200) == 0, "PCM 原样拷贝");
    CHECK(c->dur_ms == 100 && !c->truncated, "dur/truncated");
    CHECK(strcmp(c->backend, "espsr") == 0 && strcmp(c->trigger, "vad") == 0,
          "backend/trigger");
    CHECK(c->label.recognized && strcmp(c->label.room, "ke ting") == 0 &&
          c->label.cmd_id == 12, "label 透传");
    check_id(c);
    rec_clip_free(c);
}

static void t03_submit_clamp_null_label(void)
{
    static int16_t big[MAX_N + 3200];            /* 10.2 s，超上限 */
    tone(big, MAX_N + 3200);
    rec_capture_submit(big, MAX_N + 3200, "cont", NULL);
    rec_clip_t *c = take();
    CHECK(c != NULL, "超长 submit 应钳位出段");
    if (!c) return;
    CHECK(c->dur_ms == 10000, "钳位到 10s，dur=%u", c->dur_ms);
    check_wav(c, MAX_N * 2);
    CHECK(c->label.cmd_id == -1 && c->label.action == -1 &&
          c->label.room_id == -1, "NULL label 默认 -1");
    check_id(c);
    rec_clip_free(c);
}

static void t04_policy_recognized(void)
{
    static int16_t pcm[1600];
    tone(pcm, 1600);
    rec_capture_set_policy(REC_POLICY_RECOGNIZED);
    rec_label_t bad = make_label(0);
    rec_capture_submit(pcm, 1600, "vad", &bad);
    CHECK(g_n == 0, "未识别段应被 policy 过滤");
    rec_capture_stats_t st;
    rec_capture_get_stats(&st);
    CHECK(st.dropped_policy == 1, "dropped_policy=%u", st.dropped_policy);
    rec_label_t ok = make_label(1);
    rec_capture_submit(pcm, 1600, "vad", &ok);
    rec_clip_t *c = take();
    CHECK(c != NULL, "识别段应通过");
    if (c) { check_id(c); rec_clip_free(c); }   /* seq 不因被过滤段而增加 */
    rec_capture_set_policy(REC_POLICY_ALL);
}

static void t05_preroll_wrap_and_vad(void)
{
    /* 7000 样本按 333 奇数块喂入（多次回绕），pre-roll 应留最后 5120 */
    static int16_t stream[7000];
    for (int i = 0; i < 7000; i++) stream[i] = (int16_t)(i % 1000);
    for (int off = 0; off < 7000; ) {
        int n = 7000 - off < 333 ? 7000 - off : 333;
        rec_capture_tap(stream + off, n);
        off += n;
    }
    rec_capture_begin("hiesp");
    CHECK(rec_capture_active(), "begin 后应截取中");
    tap_tone_ms(300);                            /* 语音 300ms >= 250 */
    CHECK(rec_capture_active(), "语音期不应收段");
    tap_silence_ms(800);                         /* 尾静音 800ms 判停 */
    CHECK(!rec_capture_active(), "800ms 静音应自动收段");
    rec_clip_t *c = take();
    CHECK(c != NULL, "VAD 应出段");
    if (!c) return;
    /* 语音 300ms=4800 样本，尾静音 800ms=12800 样本 */
    CHECK(c->dur_ms == (PRE_N + 4800 + 12800) / 16, "dur=%u want 1420", c->dur_ms);
    CHECK(memcmp((uint8_t *)c->wav + HDR, stream + 7000 - PRE_N, PRE_N * 2) == 0,
          "pre-roll 应为时间序的最后 320ms（回绕拷贝正确）");
    CHECK(!c->truncated && strcmp(c->trigger, "hiesp") == 0, "trigger/truncated");
    check_wav(c, (PRE_N + 4800 + 12800) * 2);
    check_id(c);
    rec_clip_free(c);
}

static void t06_preroll_bigchunk(void)
{
    /* 单次 tap 超过 pre-roll 容量：只留尾部 */
    static int16_t big[8000];
    for (int i = 0; i < 8000; i++) big[i] = (int16_t)(i % 997);
    rec_capture_tap(big, 8000);
    rec_capture_begin("hiesp");
    tap_tone_ms(300);
    tap_silence_ms(800);
    rec_clip_t *c = take();
    CHECK(c != NULL, "大块 pre-roll 后应正常出段");
    if (!c) return;
    CHECK(memcmp((uint8_t *)c->wav + HDR, big + 8000 - PRE_N, PRE_N * 2) == 0,
          "超大块只留尾部 5120 样本");
    check_id(c);
    rec_clip_free(c);
}

static void t07_hard_cap_truncated(void)
{
    rec_capture_begin("cont");
    int guard = 1200;                            /* 最多喂 12s */
    while (rec_capture_active() && guard--) tap_tone_ms(10);
    CHECK(!rec_capture_active(), "持续语音应在 10s 上限截断");
    rec_clip_t *c = take();
    CHECK(c != NULL, "截断段应出段");
    if (!c) return;
    CHECK(c->truncated, "truncated 标记");
    CHECK(c->dur_ms == 10000, "dur=%u want 10000", c->dur_ms);
    check_wav(c, MAX_N * 2);
    check_id(c);
    rec_clip_free(c);
}

static void t08_no_speech_drop(void)
{
    rec_capture_stats_t before, after;
    rec_capture_get_stats(&before);
    rec_capture_begin("hiesp");
    tap_silence_ms(5000);                        /* 5s 无人说话 */
    CHECK(!rec_capture_active(), "5s 无语音应结束");
    CHECK(g_n == 0, "空段不应上传");
    rec_capture_get_stats(&after);
    CHECK(after.dropped_short == before.dropped_short + 1, "dropped_short");
}

static void t09_min_speech_threshold(void)
{
    rec_capture_begin("hiesp");
    tap_tone_ms(200);                            /* < 250ms 有效语音下限 */
    tap_silence_ms(600);
    CHECK(rec_capture_active(), "语音不足 250ms 不应触发静音收段");
    CHECK(g_n == 0, "不应出段");
    tap_silence_ms(4200);                        /* 补满 5s 窗口 -> 丢弃 */
    CHECK(!rec_capture_active() && g_n == 0, "不足下限最终按空段丢弃");
}

static void t10_finish_forced_dev_ms(void)
{
    g_host_time_us = 7000000;                    /* 假时钟推进到 7s */
    rec_capture_begin("cont");
    tap_tone_ms(400);
    rec_capture_finish();                        /* 命令窗口超时强制收段 */
    CHECK(!rec_capture_active(), "finish 后应停止");
    rec_clip_t *c = take();
    CHECK(c != NULL, "finish 应出段");
    if (!c) return;
    CHECK(c->dev_ms == 7000, "dev_ms=%u want 7000", c->dev_ms);
    CHECK(c->dur_ms == (PRE_N + 6400) / 16, "dur=%u want 720", c->dur_ms);
    check_id(c);
    rec_clip_free(c);
}

static void t11_begin_restarts_previous(void)
{
    rec_capture_begin("hiesp");
    tap_tone_ms(300);
    rec_capture_begin("cont");                   /* 连续唤醒：先收上一段 */
    rec_clip_t *c = take();
    CHECK(c != NULL, "上一段应被先收");
    if (c) {
        CHECK(strcmp(c->trigger, "hiesp") == 0, "上一段 trigger");
        CHECK(c->dur_ms == (PRE_N + 4800) / 16, "上一段 dur=%u want 620", c->dur_ms);
        check_id(c);
        rec_clip_free(c);
    }
    CHECK(rec_capture_active(), "新段应截取中");
    rec_capture_finish();                        /* 新段没说话 -> 丢弃 */
    CHECK(g_n == 0, "空的新段应丢弃");
}

static void t12_mark_label(void)
{
    rec_capture_begin("hiesp");
    tap_tone_ms(300);
    rec_label_t lb = make_label(1);
    strcpy(lb.mn_text, "da kai ke ting de deng");
    strcpy(lb.room, "ke ting");
    lb.action = 0; lb.cmd_id = 12;
    rec_capture_mark(&lb);
    rec_capture_finish();
    rec_clip_t *c = take();
    CHECK(c != NULL, "mark 后 finish 应出段");
    if (!c) return;
    CHECK(c->label.recognized && strcmp(c->label.mn_text, "da kai ke ting de deng") == 0 &&
          c->label.cmd_id == 12, "mark 预标注应透传到 clip");
    check_id(c);
    rec_clip_free(c);
}

static void t12b_mark_after_finalize(void)
{
    /* 现场时序：识别（阻塞）期间采集 VAD 已自动收段入队，结果回来后才 mark。
     * 此时段已 s_active=false，mark 必须回写已入队 clip 的标签。 */
    rec_capture_begin("hiesp");
    tap_tone_ms(300);
    tap_silence_ms(800);                          /* 尾静音判停，自动收段入队 */
    CHECK(!rec_capture_active(), "静音判停后应已收段");

    rec_clip_t *c = peek();
    CHECK(c != NULL, "clip 已入队");
    if (!c) return;
    /* 封盘时还是默认标签：未识别 */
    CHECK(!c->label.recognized, "封盘默认应为拒识");

    rec_label_t lb = make_label(1);
    strcpy(lb.mn_text, "can ting deng she zhi cheng bai guang");
    strcpy(lb.room, "can ting");
    lb.action = 8; lb.arg = 1; lb.cmd_id = -1;
    rec_capture_mark(&lb);                         /* 结果回来：回写已入队段 */

    c = take();
    CHECK(c != NULL, "取出入队 clip");
    if (!c) return;
    CHECK(c->label.recognized &&
          strcmp(c->label.room, "can ting") == 0 &&
          c->label.action == 8 && c->label.arg == 1 &&
          strcmp(c->label.mn_text, "can ting deng she zhi cheng bai guang") == 0,
          "mark 应回写已入队 clip 的识别标签");
    check_id(c);
    rec_clip_free(c);
}

static void t13_disable_finalizes_and_noop(void)
{
    static int16_t pcm[1600];
    tone(pcm, 1600);
    rec_capture_begin("hiesp");
    tap_tone_ms(300);
    rec_capture_set_enable(false);               /* 关闭开关：立即收段 */
    CHECK(!rec_capture_active(), "关闭后应停止截取");
    rec_clip_t *c = take();
    CHECK(c != NULL, "关闭时在途段应收掉不丢");
    if (c) { check_id(c); rec_clip_free(c); }

    rec_capture_submit(pcm, 1600, "vad", NULL);  /* 关闭期间全部 no-op */
    rec_capture_begin("hiesp");
    tap_tone_ms(100);
    CHECK(g_n == 0 && !rec_capture_active(), "关闭期间 submit/begin/tap 均无效");
    rec_capture_set_enable(true);

    /* 开关持久化到 NVS（stub 内存 KV 可查） */
    size_t len = 0;
    const rec_cfg_t *saved = host_nvs_find("store", "rec", &len);
    CHECK(saved && len == sizeof(rec_cfg_t) && saved->magic == REC_CFG_MAGIC &&
          saved->enable, "cfg 应写 NVS 且 enable=true");
}

static void t14_stats_and_leaks(void)
{
    rec_capture_stats_t st;
    rec_capture_get_stats(&st);
    CHECK(st.submitted == 4, "submitted=%u want 4", st.submitted);
    CHECK(st.captured == 8, "captured=%u want 8", st.captured);
    CHECK(st.dropped_short == 3, "dropped_short=%u want 3", st.dropped_short);
    CHECK(st.dropped_policy == 1, "dropped_policy=%u want 1", st.dropped_policy);
    CHECK(st.alloc_fail == 0, "alloc_fail=%u", st.alloc_fail);
    CHECK(g_expect_seq == 11, "累计出段=%u want 11", g_expect_seq);
    CHECK(g_n == 0, "sink 无遗留 clip");
    CHECK(g_host_heap_live == 1, "heap 存活块=%zu want 1（仅 pre-roll 常驻）",
          g_host_heap_live);
}

/* ---------- fixture 导出（跨语言契约测试素材） ---------- */
static void dump_clip(const char *dir, const char *name, rec_clip_t *c)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.wav", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) { printf("  FAIL 无法写 fixture %s\n", path); g_fails++; return; }
    fwrite(c->wav, 1, c->bytes, f);
    fclose(f);
    printf("  fixture: %s (%zu bytes, %u ms)\n", path, c->bytes, c->dur_ms);
}

static void t15_dump_fixtures(const char *dir)
{
    static int16_t pcm[8000];                    /* 500 ms */
    tone(pcm, 8000);
    rec_label_t lb = make_label(1);
    strcpy(lb.room, "ke ting");
    lb.action = 0;
    rec_capture_submit(pcm, 8000, "vad", &lb);
    rec_clip_t *c = take();
    if (c) { dump_clip(dir, "fixture_submit", c); rec_clip_free(c); }

    rec_capture_begin("hiesp");                  /* 实时链路：pre-roll+VAD */
    tap_tone_ms(400);
    tap_silence_ms(800);
    c = take();
    if (c) { dump_clip(dir, "fixture_live", c); rec_clip_free(c); }

    rec_capture_begin("cont");                   /* 10s 截断段 */
    int guard = 1200;
    while (rec_capture_active() && guard--) tap_tone_ms(10);
    c = take();
    if (c) { dump_clip(dir, "fixture_trunc", c); rec_clip_free(c); }
}

int main(int argc, char **argv)
{
    const char *dump_dir = NULL;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--dump-dir") && i + 1 < argc) dump_dir = argv[++i];

    RUN(t01_init_defaults);
    RUN(t02_submit_wav_id_label);
    RUN(t03_submit_clamp_null_label);
    RUN(t04_policy_recognized);
    RUN(t05_preroll_wrap_and_vad);
    RUN(t06_preroll_bigchunk);
    RUN(t07_hard_cap_truncated);
    RUN(t08_no_speech_drop);
    RUN(t09_min_speech_threshold);
    RUN(t10_finish_forced_dev_ms);
    RUN(t11_begin_restarts_previous);
    RUN(t12_mark_label);
    RUN(t12b_mark_after_finalize);
    RUN(t13_disable_finalizes_and_noop);
    RUN(t14_stats_and_leaks);
    if (dump_dir) t15_dump_fixtures(dump_dir);

    printf("\n%s: %d checks, %d failures\n", g_fails ? "FAIL" : "PASS",
           g_checks, g_fails);
    return g_fails ? 1 : 0;
}