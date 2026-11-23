#ifndef NCNN_PROBE_H
#define NCNN_PROBE_H

#ifdef __cplusplus
extern "C" {
#endif

/* 启动时自检裁剪后的 ncnn 是否可用（层表 + 内存加载 param）。
 * 只是想看结果的话，串口日志里搜 "ncnn:" 即可。
 * 不需要这段自检时，删掉 main.c 里的调用即可，组件不受影响。 */
void ncnn_probe(void);

#ifdef __cplusplus
}
#endif

#endif /* NCNN_PROBE_H */
