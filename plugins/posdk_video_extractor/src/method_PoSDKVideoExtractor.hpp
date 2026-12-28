/**
 * @file method_PoSDKVideoExtractor.hpp
 * @brief Built-in PoSDK Video Frame Extractor method | 内置 PoSDK 视频拆帧方法实现
 * @copyright Copyright (c) 2026 Qi Cai
 */

#ifndef PO_CORE_METHOD_POSDK_VIDEO_EXTRACTOR_HPP
#define PO_CORE_METHOD_POSDK_VIDEO_EXTRACTOR_HPP

#include <po_core.hpp>
#include "video_frame_utils.hpp"
#include <po_core/po_logger.hpp>
#include <string>
#include <vector>

namespace PoSDKPlugin
{
    /**
     * @brief Video frame extraction method plugin | 视频拆帧方法插件类
     * @details Consumes data_video (or video_path fallback), extracts frames via native
     *          AVFoundation on Apple or OpenCV VideoCapture cross-platform, and produces
     *          data_images + data_camera_models + frame_map.json.
     */
    class MethodPoSDKVideoExtractor : public PoSDK::Interface::MethodPresetProfiler
    {
    public:
        MethodPoSDKVideoExtractor();
        ~MethodPoSDKVideoExtractor() override = default;

        const std::string &GetType() const override;

        PoSDK::Interface::DataPtr Run() override;

    private:
        PoSDK::video_extractor::VideoExtractOptions LoadOptions() const;
    };

} // namespace PoSDKPlugin

#endif // PO_CORE_METHOD_POSDK_VIDEO_EXTRACTOR_HPP
