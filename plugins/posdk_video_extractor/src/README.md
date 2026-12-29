# Video Frame Extractor for PoMVG

English | [简体中文](https://github.com/pose-only-vision/PoSDK-plugins/blob/main/plugins/posdk_video_extractor/README_zh.md)

<!-- posdk:readme-metadata:v1:start -->
- Plugin ID: `posdk_video_extractor`
- Version: `1.0.3`
- Type: `method`
- Systems: `macos`
- Architectures: `arm64`
- Inputs: `data_video`
- Outputs: `data_images`, `data_camera_models`
<!-- posdk:readme-metadata:v1:end -->

## Overview

`posdk_video_extractor` is a PoSDK Marketplace method plugin that decodes video sources into calibrated image sequences (`data_images`) and camera intrinsics priors (`data_camera_models`) for SfM reconstruction.

Key features:
- **macOS AVFoundation hardware-accelerated decoding** (`420v` NV12 + `Accelerate/vImage` conversion/rotation, HDR `32BGRA` Rec.709 tone-mapping fallback, zero-copy `CGImage`, and bounded parallel encoding pool) with automatic OpenCV `VideoCapture` fallback.
- **`smart_keyframe` adaptive selection**: cached KLT optical flow pyramids, `USAC_FAST` homography parallax gating, `CV_16S` Laplacian sharpness window, and high-fps (`>35fps`) safe-cruise stride.
- **Timed QuickTime / EXIF metadata preservation**: embeds per-frame focal length (`focal_length.35mm_equivalent`), device make/model, and exposure metadata into extracted JPEG/PNG files and emits `frame_map.json`.
- **Sampling & quality controls**: stride sampling, uniform FPS resampling, time range slicing, automatic uniform thinning under `max_frames`, display rotation transform (`preferredTransform`), and Laplacian sharpness selection/filtering.

## Installation and usage

1. Open PoMVG v3.0.0 GUI and go to **Plugin Manager → Marketplace**.
2. Install **`data_video`** first, then install **`posdk_video_extractor`** (declares required dependency `data_video >= 1.0.0`).
3. Download the companion Video-to-3D workflow bundle from GitHub Releases:
   <https://github.com/pose-only-vision/PoSDK-plugins/releases/tag/posdk-workflow-pomvg-video-calib-blind-v1.0.3>
   - **Direct open (Consumer & Developer GUI)**: open `pomvg-video-calib-blind.posdk` via **File → Open Project...**.
   - **Signed Workflow Package (Developer GUI / CLI)**: use `pomvg-video-calib-blind-1.0.3.posflow` from the Workflow Marketplace (`account.posdk.net`) or GitHub Releases.
4. Double-click the **Video Source** node to select a `.mov`/`.mp4` video, folder, or `.vidlist`, adjust extractor parameters if needed, and run the pipeline through CoFEM, PoseLib+PPOopt two-view, Rotation Averaging, PurePosePA-Lie PoseEngine (9-DoF self-calibration), and HAR analytical 3D reconstruction.

## Configuration and validation

Key options in `posdk_video_extractor.ini`:
- `target_fps` (default `0.0` in plugin / `2.0` in companion workflow): uniform time-based resampling rate in FPS (`0` uses `frame_stride`).
- `frame_stride` (default `1`): keep 1 frame every `N` decoded frames when `target_fps = 0`.
- `max_frames` (default `0` in plugin / `300` in companion workflow): maximum extracted frames across all input videos (`0` = unlimited).
- `auto_stride_for_max_frames` (default `true`): evenly thin across the full time span instead of truncating early.
- `preserve_timed_exif` (default `true`): embed QuickTime / live-photo-info timed focal length and device metadata on macOS.
- `apply_display_transform` (default `true`): apply track `preferredTransform` so portrait/rotated videos are upright.
- `sharpest_in_window` (default `false`) and `min_sharpness_laplacian` (default `0.0`): sharpness-based frame selection and blur filtering.

No external downloads or network access are required during installation (`install.sh` is a no-op). Tested on macOS 15.0+ (`arm64`) against PoSDK Plugin SDK v3.0.0 (ABI epoch 2).

## License and attribution

Licensed under the Mozilla Public License Version 2.0 (`MPL-2.0`). See `licenses/MPL-2.0.txt`. Uses host-provided OpenCV 4.13.0 (Apache-2.0) and Apple macOS AVFoundation system frameworks. Source and dependency disclosures follow the `open_plugin_open_dependencies` distribution model.
