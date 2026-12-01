libjpeg-turbo 3.1.2 (静态库, 仅使用其 JPEG 压缩功能)
=====================================================

来源: https://github.com/libjpeg-turbo/libjpeg-turbo (tag 3.1.2)

构建环境与参数 (w64devkit GCC 16.2.0, MinGW Makefiles):
  -DWITH_SIMD=0 -DENABLE_SHARED=0 -DWITH_TURBOJPEG=0
  -DWITH_TOOLS=0 -DWITH_TESTS=0 -DCMAKE_BUILD_TYPE=Release

本目录只包含运行所需的公共头文件与 libjpeg.a:
  jpeglib.h jmorecfg.h jpegint.h jerror.h jconfig.h libjpeg.a

用途:
  空间曲线混淆保存 JPG 时使用 libjpeg-turbo 编码:
  - 质量 95 (JPG_SAVE_QUALITY)
  - 4:4:4 色度, 不做色度抽样
  - optimize_coding = TRUE (优化哈夫曼表)
  - 默认使用渐进式 JPEG; 编译时定义 FQT_JPEG_BASELINE 可回退 baseline

许可证: IJG / BSD-3-Clause, 详见 README.ijg 与 LICENSE.md
