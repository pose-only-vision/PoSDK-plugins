# PoMVG 视频源插件（Video Source）

[English](https://github.com/pose-only-vision/PoSDK-plugins/blob/main/plugins/data_video/README.md) | 简体中文

<!-- posdk:readme-metadata:v1:start -->
- 插件 ID: `data_video`
- 版本: `1.0.1`
- 类型: `data`
- 系统: `macos`
- 架构: `arm64`
- 输入: —
- 输出: `data_video`
<!-- posdk:readme-metadata:v1:end -->

## 概述

`data_video` 是 PoSDK 插件市场数据插件，用于为 SfM 视频拆帧工作流加载并校验视频输入源。

支持的输入格式：
- 单个视频文件（校验容器魔数）：`.mov`、`.mp4`、`.m4v`、`.avi`、`.mkv`、`.webm`
- 包含上述视频文件的目录
- `.vidlist` 文本清单（格式：`count\n<path>\t<0|1>\n`）

## 安装与使用

1. 打开 PoMVG v3.0.0 GUI，进入 **插件管理器 → 插件市场**。
2. 先安装 **`data_video`**，再安装 **`posdk_video_extractor`**（依赖 `data_video >= 1.0.0`）。
3. 从 GitHub Releases 下载配套视频转三维工作流包：
   <https://github.com/pose-only-vision/PoSDK-plugins/releases/tag/posdk-workflow-pomvg-video-calib-blind-v1.0.0>
   - **直接打开（Consumer 与 Developer GUI 均支持）**：通过 **文件 → 打开项目...** 打开 `pomvg-video-calib-blind.posdk`。
   - **签名工作流包（Developer GUI / CLI）**：使用 `pomvg-video-calib-blind-1.0.0.posflow` 及签名索引 `index.json`、`index.json.signature.json`、`marketplace-root.pem`。
4. 双击 **Video Source** 节点关联视频文件、目录或 `.vidlist`，即可运行工作流。

## 配置与验证

- 安装阶段无需额外配置或联网下载（`install.sh` 为空操作）。
- 输出端口：`data_video`（`VideoPaths`）。
- 与 `posdk_video_extractor` 连接后输出 `data_images` 与 `data_camera_models`。
- 已在 macOS 15.0+（`arm64`）与 PoSDK Plugin SDK v3.0.0（ABI epoch 2）环境下完成构建与验证。

## 许可与署名

采用 Mozilla Public License Version 2.0（`MPL-2.0`）许可，详见 `licenses/MPL-2.0.txt`。遵循 `open_plugin_open_dependencies` 开源插件与开源依赖发布模式。
