# Video Source for PoMVG

English | [简体中文](https://github.com/pose-only-vision/PoSDK-plugins/blob/main/plugins/data_video/README_zh.md)

<!-- posdk:readme-metadata:v1:start -->
- Plugin ID: `data_video`
- Version: `1.0.2`
- Type: `data`
- Systems: `macos`
- Architectures: `arm64`
- Inputs: —
- Outputs: `data_video`
<!-- posdk:readme-metadata:v1:end -->

## Overview

`data_video` is a PoSDK Marketplace data plugin that loads and validates video inputs for SfM frame extraction workflows.

Supported inputs:
- Single video files (container magic verified): `.mov`, `.mp4`, `.m4v`, `.avi`, `.mkv`, `.webm`
- Video folders containing supported video files
- `.vidlist` text manifests (`count\n<path>\t<0|1>\n`)

## Installation and usage

1. Open PoMVG v3.0.0 GUI and go to **Plugin Manager → Marketplace**.
2. Install **`data_video`** first, then install **`posdk_video_extractor`** (which declares `data_video >= 1.0.0`).
3. Download the companion Video-to-3D workflow bundle from GitHub Releases:
   <https://github.com/pose-only-vision/PoSDK-plugins/releases/tag/posdk-workflow-pomvg-video-calib-blind-v1.0.0>
   - **Direct open (Consumer & Developer GUI)**: open `pomvg-video-calib-blind.posdk` via **File → Open Project...**.
   - **Signed Workflow Package (Developer GUI / CLI)**: use `pomvg-video-calib-blind-1.0.0.posflow` together with the signed `index.json`, `index.json.signature.json`, and `marketplace-root.pem`.
4. Double-click the **Video Source** node to associate a video file, folder, or `.vidlist`, then run the workflow.

## Configuration and validation

- No extra runtime configuration or network access is required during installation (`install.sh` is a no-op).
- Output port: `data_video` (`VideoPaths`).
- Pair with `posdk_video_extractor` to decode frames and emit `data_images` and `data_camera_models`.
- Tested on macOS 15.0+ (`arm64`) against PoSDK Plugin SDK v3.0.0 (ABI epoch 2).

## License and attribution

Licensed under the Mozilla Public License Version 2.0 (`MPL-2.0`). See `licenses/MPL-2.0.txt`. Both plugin source code and dependency disclosures follow the `open_plugin_open_dependencies` distribution model.
