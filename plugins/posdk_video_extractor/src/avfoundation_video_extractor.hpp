#ifndef PO_CORE_AVFOUNDATION_VIDEO_EXTRACTOR_HPP
#define PO_CORE_AVFOUNDATION_VIDEO_EXTRACTOR_HPP

#include "video_frame_utils.hpp"
#include <string>
#include <vector>

namespace PoSDK::video_extractor
{

    bool ExtractVideoWithAVFoundation(
        const std::string &video_path,
        const std::string &output_dir,
        const VideoExtractOptions &options,
        int source_idx,
        int starting_vid,
        int max_frames_budget,
        VideoSourceSummary &out_summary,
        std::vector<ExtractedFrameRecord> &out_frames,
        std::string &out_error);

} // namespace PoSDK::video_extractor

#endif // PO_CORE_AVFOUNDATION_VIDEO_EXTRACTOR_HPP
