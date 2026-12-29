# `posdk_video_extractor` dependencies

This plugin has no external runtime downloads or plugin-private dynamic libraries. Its signed `install.sh` is a verified no-op dependency installer (`network: false`).

- Marketplace plugin dependency: `data_video >= 1.0.0` (`MPL-2.0` license, <https://github.com/pose-only-vision/PoSDK-plugins/tree/main/plugins/data_video>). Install `data_video` before `posdk_video_extractor`; the Plugin Store validates this dependency transactionally.
- PoSDK host ABI (`PoSDK::po_core`, `MPL-2.0` license): supplied by the matching PoSDK v3.0.0 host runtime (ABI epoch 2).
  - Sealed PoSDK Plugin SDK v3.0.0 `MANIFEST.sha256` digest: `d6e0fe3e061f1959f35f6e65dc747fa3db74ea63b33529a7192c796dbb3b9575`
- OpenCV 4.13.0 (`core`, `imgproc`, `imgcodecs`, `videoio`, `video`, `calib3d`): supplied by the matching PoSDK v3.0.0 host runtime (not duplicated in this package).
  - Source release: <https://github.com/opencv/opencv/releases/tag/4.13.0>
  - License: Apache-2.0
- Apple macOS system frameworks (`AVFoundation`, `CoreVideo`, `CoreMedia`, `CoreGraphics`, `ImageIO`, `Foundation`, `Accelerate`): resolved from macOS 15.0+ system libraries (not redistributed in this package).
  - Documentation: <https://developer.apple.com/av-foundation/>
  - License: Apple macOS SDK license

See `licenses/MPL-2.0.txt` for the plugin license notice.
