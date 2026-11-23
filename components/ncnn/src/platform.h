// Copyright 2017 Tencent
// SPDX-License-Identifier: BSD-3-Clause

// =============================================================================
// ncnn 在 ESP32-S3 + ESP-IDF 下的 platform.h
//
// 本文件是 ncnn 官方 src/platform.h.in 按下面这组“裁剪后”的选项展开的等价物：
//
//   NCNN_STDIO        = 1   从文件 / 内存读取 param 与 model（模型放 model 分区）
//   NCNN_STRING       = 1   用文本 param（层名按字符串查找，必须有）
//   NCNN_VALIDATION   = 0   不做层参数合法性校验，省代码体积
//   NCNN_PIXEL*       = 0   不做图像像素转换（ASR 用不到，mat_pixel*.cpp 不编译）
//   NCNN_VULKAN       = 0   ESP32-S3 没有 Vulkan
//   NCNN_THREADS      = 0   单核推理，Mutex/Thread 为空实现
//   NCNN_OPENMP       = 0   无 OpenMP
//   NCNN_SIMPLE*      = 0   用标准库（STL / math / ocv 之类不走精简实现）
//   NCNN_RUNTIME_CPU  = 0   不做 x86/ARM 指令集运行时分发（xtensa 只有通用实现）
//   NCNN_INT8 / BF16  = 0   当前先用 float32 参考实现跑通，量化以后再开
//   NCNN_BATCH        = 0   不做 batch 维推理
//   NCNN_C_API        = 0   不需要 C API（c_api.cpp 不编译）
//   NCNN_FORCE_INLINE = 1
//
// 为什么不 configure_file 生成：组件以源码形式放在 IDF 工程里，生成物会落到
// build 目录，而各 .cpp 是 `#include "platform.h"`，会优先命中 src/ 下的同名文件，
// 生成版反而永远用不上。所以这里显式定死，改裁剪开关时同步改
// components/ncnn/CMakeLists.txt 的源文件列表即可。
// =============================================================================

#ifndef NCNN_PLATFORM_H
#define NCNN_PLATFORM_H

/* ------------------------------- 功能开关 ------------------------------- */
#define NCNN_STDIO 1
#define NCNN_STRING 1
#define NCNN_VALIDATION 0
#define NCNN_SIMPLEOCV 0
#define NCNN_SIMPLEOMP 0
#define NCNN_SIMPLESTL 0
#define NCNN_SIMPLEMATH 0
#define NCNN_THREADS 0
#define NCNN_BENCHMARK 0
#define NCNN_C_API 0
#define NCNN_PLATFORM_API 0
#define NCNN_BATCH 0
#define NCNN_WINXP 0
#define NCNN_PIXEL 0
#define NCNN_PIXEL_ROTATE 0
#define NCNN_PIXEL_AFFINE 0
#define NCNN_PIXEL_DRAWING 0
#define NCNN_VULKAN 0
#define NCNN_COVERAGE 0
#define NCNN_SIMPLEVK 0
#define NCNN_SYSTEM_GLSLANG 0
#define NCNN_RUNTIME_CPU 0
#define NCNN_GNU_INLINE_ASM 0

/* x86 / ARM / MIPS / LoongArch / RISC-V 的 ISA 优化全部关闭 */
#define NCNN_AVX 0
#define NCNN_XOP 0
#define NCNN_FMA 0
#define NCNN_FMA4 0
#define NCNN_F16C 0
#define NCNN_AVX2 0
#define NCNN_AVXVNNI 0
#define NCNN_AVXVNNIINT8 0
#define NCNN_AVXVNNIINT16 0
#define NCNN_AVXNECONVERT 0
#define NCNN_AVX512 0
#define NCNN_AVX512VNNI 0
#define NCNN_AVX512BF16 0
#define NCNN_AVX512FP16 0
#define NCNN_VFPV4 0
#define NCNN_ARM82 0
#define NCNN_ARM82DOT 0
#define NCNN_ARM82FP16FML 0
#define NCNN_ARM84BF16 0
#define NCNN_ARM84I8MM 0
#define NCNN_ARM86SVE 0
#define NCNN_ARM86SVE2 0
#define NCNN_ARM86SVEBF16 0
#define NCNN_ARM86SVEI8MM 0
#define NCNN_ARM86SVEF32MM 0
#define NCNN_MSA 0
#define NCNN_LSX 0
#define NCNN_LASX 0
#define NCNN_MMI 0
#define NCNN_RVV 0
#define NCNN_ZFH 0
#define NCNN_ZVFH 0
#define NCNN_ZVFBFMIN 0
#define NCNN_ZVFBFWMA 0
#define NCNN_XTHEADVECTOR 0

/* 数值格式 */
#define NCNN_INT8 0
#define NCNN_WEIGHT_QUANT 0
#define NCNN_BF16 0
#define NCNN_FORCE_INLINE 1

#define NCNN_VERSION_STRING "20241106"
#define NCNN_VERSION_NUMBER 20241106

#include "ncnn_export.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus

#include <stddef.h>

namespace ncnn {

/* NCNN_THREADS=0：Mutex / ConditionVariable / Thread 全部空实现 */
class NCNN_EXPORT Mutex
{
public:
    Mutex() {}
    ~Mutex() {}
    void lock() {}
    void unlock() {}
};

class NCNN_EXPORT ConditionVariable
{
public:
    ConditionVariable() {}
    ~ConditionVariable() {}
    void wait(Mutex& /*mutex*/) {}
    void broadcast() {}
    void signal() {}
};

class NCNN_EXPORT Thread
{
public:
    Thread(void* (*/*start*/)(void*), void* /*args*/ = 0) {}
    ~Thread() {}
    void join() {}
};

class NCNN_EXPORT ThreadLocalStorage
{
public:
    ThreadLocalStorage() { data = 0; }
    ~ThreadLocalStorage() {}
    void set(void* value) { data = value; }
    void* get() { return data; }
private:
    void* data;
};

class NCNN_EXPORT MutexLockGuard
{
public:
    MutexLockGuard(Mutex& _mutex) : mutex(_mutex) { mutex.lock(); }
    ~MutexLockGuard() { mutex.unlock(); }
private:
    Mutex& mutex;
};

/* 没有 mmap：MappedFile 走不可用的空实现，net.cpp 会退回 fopen 读取 */
class NCNN_EXPORT MappedFile
{
public:
    MappedFile() {}
    ~MappedFile() {}
    int open(const char* /*path*/) { return -1; }
    void close() {}
    const void* mapped_ptr() const { return 0; }
    size_t size() const { return 0; }
};

static inline void swap_endianness_16(void* x)
{
    unsigned char* xx = (unsigned char*)x;
    unsigned char x0 = xx[0];
    unsigned char x1 = xx[1];
    xx[0] = x1;
    xx[1] = x0;
}

static inline void swap_endianness_32(void* x)
{
    unsigned char* xx = (unsigned char*)x;
    unsigned char x0 = xx[0];
    unsigned char x1 = xx[1];
    unsigned char x2 = xx[2];
    unsigned char x3 = xx[3];
    xx[0] = x3;
    xx[1] = x2;
    xx[2] = x1;
    xx[3] = x0;
}

} // namespace ncnn

/* 标准库（NCNN_SIMPLESTL=0） */
#include <algorithm>
#include <list>
#include <vector>
#include <stack>
#include <string>

/* 标准 math（NCNN_SIMPLEMATH=0） */
#include <math.h>
#include <fenv.h>

#endif // __cplusplus

/* ------------------------------- 日志 ------------------------------- */
#if NCNN_STDIO
#include <stdio.h>
#define NCNN_LOGE(...) do { \
    printf(__VA_ARGS__); printf("\n"); } while (0)
#else
#define NCNN_LOGE(...)
#endif

/* ---------------------------- 强制内联 ---------------------------- */
#if NCNN_FORCE_INLINE
#if defined(_MSC_VER)
    #define NCNN_FORCEINLINE __forceinline
#elif defined(__GNUC__)
    #define NCNN_FORCEINLINE inline __attribute__((__always_inline__))
#elif defined(__CLANG__)
    #if __has_attribute(__always_inline__)
        #define NCNN_FORCEINLINE inline __attribute__((__always_inline__))
    #else
        #define NCNN_FORCEINLINE inline
    #endif
#else
    #define NCNN_FORCEINLINE inline
#endif
#else
    #define NCNN_FORCEINLINE inline
#endif

#endif // NCNN_PLATFORM_H
