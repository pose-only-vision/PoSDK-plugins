#ifndef PO_CORE_SMART_KEYFRAME_SELECTOR_HPP
#define PO_CORE_SMART_KEYFRAME_SELECTOR_HPP

#include "video_frame_utils.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace PoSDK::video_extractor
{

    struct SmartKeyframeConfig
    {
        double min_parallax_frac = 0.030;
        double min_parallax_px_override = 0.0;
        double rotation_flow_frac = 0.100;
        double min_overlap_ratio = 0.52;
        double min_grid_coverage = 0.42;
        double max_time_gap_s = 1.5;
        int max_frame_gap = 75;
        int min_frame_gap = 3;
        int sharpness_window_frames = 5;
        int analysis_max_edge = 640;
        double min_sharpness_laplacian = 0.0;
        double fb_error_px = 1.5;
        double homography_ransac_px = 2.5;
    };

    struct SmartCandidateFrame
    {
        int raw_idx = 0;
        double t_s = 0.0;
        double exposure_s = 0.02;
        double zoom = 1.0;
        int width = 0;
        int height = 0;
        std::vector<unsigned char> bgra;
    };

    struct SmartCandidateInfo
    {
        int raw_idx = 0;
        double t_s = 0.0;
        double exposure_s = 0.02;
        double zoom = 1.0;
        int width = 0;
        int height = 0;
        double scale_to_output = 1.0;
    };

    struct SmartEmittedFrame
    {
        int raw_idx = 0;
        double t_s = 0.0;
        double exposure_s = 0.02;
        double zoom = 1.0;
        int width = 0;
        int height = 0;
        double sharpness_laplacian = 0.0;
        double parallax_px = 0.0;
        double overlap_ratio = 1.0;
        std::string motion_type = "safety_anchor";
        std::vector<unsigned char> bgra;
        RawFrameBuffer raw_frame;
        bool has_raw_frame = false;
    };

    /**
     * @brief Route-A smart keyframe selector using forward-backward KLT tracking,
     *        RANSAC homography parallax, local sharpness window optimization,
     *        and 4x4 spatial grid-coverage backtracking to prevent track breaks.
     */
    class SmartKeyframeSelector
    {
    public:
        explicit SmartKeyframeSelector(const VideoExtractOptions &options);
        ~SmartKeyframeSelector();

        SmartKeyframeSelector(const SmartKeyframeSelector &) = delete;
        SmartKeyframeSelector &operator=(const SmartKeyframeSelector &) = delete;

        static SmartKeyframeConfig ResolveConfig(const VideoExtractOptions &options);

        // Push one decoded BGRA frame in chronological order; appends 0 or more
        // selected keyframes to out_emitted.
        void PushFrame(SmartCandidateFrame &&frame,
                       std::vector<SmartEmittedFrame> &out_emitted);

        // Fast path: accept precomputed upright analysis gray image and a synchronous
        // lazy capture callback invoked ONLY if the frame is retained or emitted.
        // Emitted frames carry raw_frame (or cached bgra if min_sharpness_laplacian > 0)
        // so full-res color conversion can run off the decode thread.
        void PushFrameWithGray(const SmartCandidateInfo &info,
                               const unsigned char *gray,
                               int gray_w,
                               int gray_h,
                               int gray_stride,
                               const std::function<RawFrameBuffer()> &capture_raw,
                               std::vector<SmartEmittedFrame> &out_emitted);

        // Hint for high-FPS safe-cruise adaptive stride: returns true whenever
        // full-rate analysis should be preserved (e.g. before anchor, in sharpness
        // window, or approaching parallax/rotation/overlap/coverage thresholds).
        bool ShouldPreferFullRate() const;

        // Flush any pending sharpness window or tail safety anchor at end of clip.
        void Finish(std::vector<SmartEmittedFrame> &out_emitted);

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

} // namespace PoSDK::video_extractor

#endif // PO_CORE_SMART_KEYFRAME_SELECTOR_HPP
