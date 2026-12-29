#ifndef PO_CORE_VIDEO_FRAME_UTILS_HPP
#define PO_CORE_VIDEO_FRAME_UTILS_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace PoSDK::video_extractor
{
    enum class RawPixelFormat
    {
        BGRA,
        NV12,
    };

    struct RawFrameBuffer
    {
        RawPixelFormat format = RawPixelFormat::BGRA;
        int raw_w = 0;
        int raw_h = 0;
        int rotation_cw_deg = 0;
        bool is_full_range = false;
        bool is_bt601 = false;
        // Tightly packed bytes:
        // - BGRA: raw_w * raw_h * 4 bytes.
        // - NV12: Y plane (raw_w * raw_h) followed by interleaved CbCr plane
        //         (cbcr_w * cbcr_h * 2), where cbcr_w = (raw_w + 1) / 2, cbcr_h = (raw_h + 1) / 2.
        std::vector<unsigned char> data;

        bool empty() const { return raw_w <= 0 || raw_h <= 0 || data.empty(); }
    };

    struct VideoExtractOptions
    {
        std::string sampling_mode = "all";
        std::string keyframe_preset = "balanced";
        double kf_min_parallax_px = 0.0;
        double kf_min_overlap_ratio = 0.0;
        double kf_max_time_gap_sec = 0.0;
        int kf_sharpness_window = 0;
        int frame_stride = 1;
        double target_fps = 0.0;
        int max_frames = 0;
        bool auto_stride_for_max_frames = true;
        double start_time_sec = 0.0;
        double end_time_sec = 0.0;
        std::string image_format = "jpg";
        int jpeg_quality = 94;
        int max_image_edge = 0;
        bool sharpest_in_window = false;
        double min_sharpness_laplacian = 0.0;
        bool preserve_timed_exif = true;
        bool apply_display_transform = true;
        double default_fov_deg = 0.0;
    };

    struct ExtractedFrameRecord
    {
        int vid = 0;
        int source_idx = 0;
        int raw_idx = 0;
        double t_s = 0.0;
        double zoom = 1.0;
        double exposure_s = 0.02;
        int f35_mm = 26;
        double exif_fx_px = 0.0;
        double sharpness_laplacian = 0.0;
        double parallax_px = 0.0;
        double overlap_ratio = 1.0;
        std::string motion_type = "safety_anchor";
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::string file;
        std::string full_path;
        std::string make;
        std::string model;
        std::string software;
    };

    struct VideoSourceSummary
    {
        std::string video_path;
        std::string make;
        std::string model;
        std::string software;
        double duration_s = 0.0;
        double fps = 0.0;
        std::uint32_t raw_width = 0;
        std::uint32_t raw_height = 0;
        std::uint32_t output_width = 0;
        std::uint32_t output_height = 0;
        int rotation_cw_deg = 0;
        int raw_frames = 0;
        int live_meta_count = 0;
        std::string backend;
    };

    // Pure C++ / OpenCV-backed image helpers (no OpenCV headers exposed here)
    std::size_t ExpectedNV12ByteSize(int raw_w, int raw_h);

    bool ConvertNV12ToUprightBGRA(
        const unsigned char *y_plane,
        int y_stride,
        const unsigned char *uv_plane,
        int uv_stride,
        int raw_w,
        int raw_h,
        int rotation_cw_deg,
        bool is_full_range,
        bool is_bt601,
        std::vector<unsigned char> &dst_bgra,
        int &dst_w,
        int &dst_h);

#ifdef __APPLE__
    bool ConvertNV12ToUprightBGRAVImage(
        const unsigned char *y_plane,
        int y_stride,
        const unsigned char *uv_plane,
        int uv_stride,
        int raw_w,
        int raw_h,
        int rotation_cw_deg,
        bool is_full_range,
        bool is_bt601,
        std::vector<unsigned char> &dst_bgra,
        int &dst_w,
        int &dst_h);
#endif

    bool MaterializeRawFrameToUprightBGRA(
        const RawFrameBuffer &raw,
        int max_edge,
        std::vector<unsigned char> &dst_bgra,
        int &dst_w,
        int &dst_h);

    void ApplyOrthogonalTransformBGRA(
        const unsigned char *src_bgra,
        int src_w,
        int src_h,
        int src_stride,
        int rotation_cw_deg,
        std::vector<unsigned char> &dst_bgra,
        int &dst_w,
        int &dst_h);

    void ResizeBGRAIfNeeded(
        std::vector<unsigned char> &bgra,
        int &w,
        int &h,
        int max_edge);

    double ComputeLaplacianVarianceBGRA(
        const unsigned char *bgra,
        int w,
        int h,
        int stride_bytes);

    bool WriteEncodedImageBGRA(
        const unsigned char *bgra,
        int w,
        int h,
        const std::string &output_path,
        const std::string &image_format,
        int jpeg_quality);

    double ComputeFocalLengthPxFromFov(double fov_deg, int width, int height);
    double ComputeFocalLengthPxFromF35(double f35_mm, int width, int height);
    double ComputeF35FromFov(double fov_deg, int width, int height);

} // namespace PoSDK::video_extractor

#endif // PO_CORE_VIDEO_FRAME_UTILS_HPP
