# PoMVG 视频拆帧器（Video Frame Extractor）

[English](https://github.com/pose-only-vision/PoSDK-plugins/blob/main/plugins/posdk_video_extractor/README.md) | 简体中文

<!-- posdk:readme-metadata:v1:start -->
- 插件 ID: `posdk_video_extractor`
- 版本: `1.0.3`
- 类型: `method`
- 系统: `macos`
- 架构: `arm64`
- 输入: `data_video`
- 输出: `data_images`, `data_camera_models`
<!-- posdk:readme-metadata:v1:end -->

## 概述

`posdk_video_extractor` 是 PoSDK 插件市场方法插件，用于将视频源解码为带相机内参先验的图像序列（`data_images` 与 `data_camera_models`），直接衔接后续 SfM 三维重建流程。

主要特性：
- **macOS AVFoundation 硬件加速解码**（`420v` NV12 + `Accelerate/vImage` 转换旋转、HDR `32BGRA` Rec.709 色调映射回退、零拷贝 `CGImage` 与有界并行编码池），并内置 OpenCV `VideoCapture` 回退通道。
- **`smart_keyframe` 自适应关键帧抽取**：KLT 光流金字塔缓存复用、`USAC_FAST` 单应视差门控、`CV_16S` 清晰度窗口优选及高帧率（`>35fps`）安全巡航步长。
- **时序 QuickTime / EXIF 元数据保留**：在提取的 JPEG/PNG 中写入逐帧焦距（含 `focal_length.35mm_equivalent`）、设备型号与曝光信息，并输出 `frame_map.json`。
- **采样与质量控制**：支持步长抽帧、目标帧率均匀重采样、起止时间裁剪、`max_frames` 全时域均匀抽样、视频显示旋转变换（`preferredTransform`）以及拉普拉斯清晰度优选/过滤。

## 安装与使用

1. 打开 PoMVG v3.0.0 GUI，进入 **插件管理器 → 插件市场**。
2. 先安装 **`data_video`**，再安装 **`posdk_video_extractor`**（声明必选依赖 `data_video >= 1.0.0`）。
3. 从 GitHub Releases 下载配套视频转三维工作流包：
   <https://github.com/pose-only-vision/PoSDK-plugins/releases/tag/posdk-workflow-pomvg-video-calib-blind-v1.0.3>
   - **直接打开（Consumer 与 Developer GUI 均支持）**：通过 **文件 → 打开项目...** 打开 `pomvg-video-calib-blind.posdk`。
   - **签名工作流包（Developer GUI / CLI）**：可通过工作流市场（`account.posdk.net`）或 GitHub Releases 获取 `pomvg-video-calib-blind-1.0.3.posflow`。
4. 双击 **Video Source** 节点关联 `.mov`/`.mp4` 视频、视频目录或 `.vidlist`，按需调整拆帧参数后即可运行完整的 CoFEM → PoseLib+PPOopt 双视图 → 旋转平均 → PurePosePA-Lie（9 自由度自标定）→ HAR 解析三维重建流程。

## 配置与验证

`posdk_video_extractor.ini` 常用参数：
- `target_fps`（插件默认 `0.0` / 配套工作流默认 `2.0`）：按目标帧率均匀重采样（`0` 表示改用 `frame_stride`）。
- `frame_stride`（默认 `1`）：在 `target_fps = 0` 时每 `N` 帧保留 `1` 帧。
- `max_frames`（插件默认 `0` / 配套工作流默认 `300`）：跨全部输入视频的最大输出帧数（`0` 表示不限制）。
- `auto_stride_for_max_frames`（默认 `true`）：超限时在完整时间范围内均匀抽样而非提前截断。
- `preserve_timed_exif`（默认 `true`）：在 macOS 上保留 QuickTime / live-photo-info 时序焦距与设备元数据。
- `apply_display_transform`（默认 `true`）：应用视频轨道 `preferredTransform`，确保竖屏/旋转视频输出为正向。
- `sharpest_in_window`（默认 `false`）与 `min_sharpness_laplacian`（默认 `0.0`）：窗口内选最清晰帧与模糊帧过滤。

安装阶段无需联网下载外部依赖（`install.sh` 为空操作）。已在 macOS 15.0+（`arm64`）与 PoSDK Plugin SDK v3.0.0（ABI epoch 2）环境下完成构建与验证。

## 许可与署名

采用 Mozilla Public License Version 2.0（`MPL-2.0`）许可，详见 `licenses/MPL-2.0.txt`。运行时使用宿主提供的 OpenCV 4.13.0（Apache-2.0）与 Apple macOS AVFoundation 系统框架。遵循 `open_plugin_open_dependencies` 开源插件与开源依赖发布模式。
