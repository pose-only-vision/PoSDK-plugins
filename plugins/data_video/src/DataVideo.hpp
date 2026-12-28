#ifndef _POSDK_PLUGIN_DATA_VIDEO_
#define _POSDK_PLUGIN_DATA_VIDEO_

#include <po_core.hpp>
#include <po_core/po_logger.hpp>
#include <string>
#include <vector>

namespace PoSDKPlugin
{
    using namespace PoSDK::Interface;
    using namespace PoSDK::types;

    // Video source data management class | 视频源数据管理类
    // Responsible for managing video input paths, container validation, and .vidlist serialization
    // 负责管理视频输入路径、容器校验及 .vidlist 清单序列化
    class DataVideo : public DataIO
    {
    public:
        const std::string &GetType() const override;

        DataDetails Details() const override
        {
            DataDetails details;
            details.coreTypeName = "VideoPaths";
            details.readme = "Input video file paths and stream metadata for frame extraction.";
            return details;
        }

        DataVideo()
        {
            LOG_DEBUG_ZH << "[DataVideo] 视频源数据管理器已初始化";
            LOG_DEBUG_EN << "[DataVideo] Video data manager initialized";
        }

        void *GetData() override
        {
            return static_cast<void *>(&video_paths_);
        }

        DataPtr CopyData() const override
        {
            auto copy = std::make_shared<DataVideo>();
            copy->video_paths_ = video_paths_;
            return copy;
        }

        std::vector<std::string> GetSupportedOutputTypes() const override
        {
            return {".vidlist"};
        }

        bool Save(const std::string &path = "",
                  const std::string &filename = "",
                  const std::string &extension = ".vidlist") override;

        bool Load(const std::string &path,
                  const std::string &file_type = "vidlist") override;

        void AddVideosFromFolder(const std::string &folder_path);

        static bool IsSupportedVideoExtension(const std::string &ext_or_path);
        static bool ValidateVideoFile(const std::string &file_path);

        FUNC_INTERFACE_BEGIN
        CALL(AddVideosFromFolder, STR())
        FUNC_INTERFACE_END

    private:
        VideoPaths video_paths_;
    };

} // namespace PoSDKPlugin
#endif
