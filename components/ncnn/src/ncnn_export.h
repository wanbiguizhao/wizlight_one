// Copyright 2017 Tencent
// SPDX-License-Identifier: BSD-3-Clause

// 静态库构建下的导出宏。
// 官方 ncnn 用 CMake 的 GenerateExportHeader 生成此文件（Windows 下区分 DLL 导入/导出），
// ESP-IDF 里 ncnn 是静态库，全部宏展开为空即可。

#ifndef NCNN_EXPORT_H
#define NCNN_EXPORT_H

#define NCNN_EXPORT
#define NCNN_NO_EXPORT
#define NCNN_DEPRECATED __attribute__((deprecated))
#define NCNN_DEPRECATED_EXPORT
#define NCNN_DEPRECATED_NO_EXPORT

#endif // NCNN_EXPORT_H
