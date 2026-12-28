# `data_video` dependencies

This plugin has no external runtime downloads or plugin-private dynamic libraries. Its signed `install.sh` is a verified no-op dependency installer (`network: false`).

- PoSDK host ABI (`PoSDK::po_core`, `MPL-2.0` license): supplied by the matching PoSDK v3.0.0 host runtime (ABI epoch 2).
  - Repository: <https://github.com/pose-only-vision/PoSDK-plugins>
  - Sealed PoSDK Plugin SDK v3.0.0 `MANIFEST.sha256` digest: `d6e0fe3e061f1959f35f6e65dc747fa3db74ea63b33529a7192c796dbb3b9575`
- macOS system C++ runtime (`/usr/lib/libc++.1.dylib`, `/usr/lib/libSystem.B.dylib`): provided by macOS 15.0+ (Apple macOS SDK license).

See `licenses/MPL-2.0.txt` for the plugin license notice.
