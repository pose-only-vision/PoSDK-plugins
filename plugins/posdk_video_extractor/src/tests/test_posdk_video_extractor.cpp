#include <gtest/gtest.h>
#include <po_core.hpp>
#include <po_core/output_directory_manager.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    struct DynamicVideoPluginEnv : public ::testing::Environment
    {
        void SetUp() override
        {
            // Verify neither plugin is registered as a core built-in.
            EXPECT_FALSE(PoSDK::FactoryData::IsBuiltInType("data_video"));
            EXPECT_FALSE(PoSDK::FactoryMethod::IsBuiltInType("posdk_video_extractor"));

            PoSDK::Plugin::MapPlugin methods;
            PoSDK::Plugin::MapPlugin data;
#ifdef POSDK_VIDEO_EXTRACTOR_PLUGIN_PATH
            methods["posdk_video_extractor"] = POSDK_VIDEO_EXTRACTOR_PLUGIN_PATH;
#endif
#ifdef POSDK_DATA_VIDEO_PLUGIN_PATH
            data["data_video"] = POSDK_DATA_VIDEO_PLUGIN_PATH;
#endif
            PoSDK::FactoryRegistry::ReplacePluginRegistry(std::move(methods), std::move(data));
        }
    };

    ::testing::Environment *const kVideoPluginEnv =
        ::testing::AddGlobalTestEnvironment(new DynamicVideoPluginEnv);
    struct TempDirGuard
    {
        fs::path path;
        explicit TempDirGuard(const std::string &name)
        {
            const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
            path = fs::temp_directory_path() / (name + "_" + std::to_string(ts));
            fs::create_directories(path);
        }
        ~TempDirGuard()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    };

    bool WriteBytes(const fs::path &p, const std::vector<unsigned char> &bytes)
    {
        std::ofstream ofs(p, std::ios::binary);
        if (!ofs.is_open()) return false;
        ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return ofs.good();
    }

    bool CreateSyntheticVideo(fs::path &out_path, int num_frames, int w, int h, double fps, bool vary_sharpness)
    {
        struct Candidate
        {
            const char *ext;
            int fourcc;
        };
        const Candidate candidates[] = {
            {".mp4", cv::VideoWriter::fourcc('a', 'v', 'c', '1')},
            {".mp4", cv::VideoWriter::fourcc('m', 'p', '4', 'v')},
            {".mov", cv::VideoWriter::fourcc('a', 'v', 'c', '1')},
            {".avi", cv::VideoWriter::fourcc('M', 'J', 'P', 'G')},
        };
        cv::VideoWriter writer;
        for (const auto &c : candidates)
        {
            fs::path p = out_path;
            p.replace_extension(c.ext);
            if (writer.open(p.string(), c.fourcc, fps, cv::Size(w, h), true) && writer.isOpened())
            {
                out_path = p;
                break;
            }
        }
        if (!writer.isOpened())
            return false;

        for (int i = 0; i < num_frames; ++i)
        {
            cv::Mat img(h, w, CV_8UC3, cv::Scalar(30, 30, 30));
            const int cx = 40 + (i * 12) % std::max(1, w - 80);
            const int cy = 40 + (i * 7) % std::max(1, h - 80);
            // Make index i % 3 == 1 super crisp, others blurred when vary_sharpness=true
            for (int r = 0; r < h; r += 16)
            {
                for (int c = 0; c < w; c += 16)
                {
                    if (((r / 16) + (c / 16)) % 2 == 0)
                        cv::rectangle(img, cv::Rect(c, r, 12, 12), cv::Scalar(220, 220, 220), cv::FILLED);
                }
            }
            cv::circle(img, cv::Point(cx, cy), 18, cv::Scalar(40, 180, 240), cv::FILLED);
            if (vary_sharpness && (i % 3 != 1))
            {
                cv::GaussianBlur(img, img, cv::Size(15, 15), 5.0);
            }
            writer.write(img);
        }
        writer.release();
        return fs::exists(out_path) && fs::file_size(out_path) > 0;
    }

    std::string ReadText(const fs::path &p)
    {
        std::ifstream ifs(p);
        if (!ifs.is_open()) return {};
        return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }
} // namespace

TEST(DataVideoTest, MagicValidationFolderAndVidlistRoundTrip)
{
    TempDirGuard tmp("posdk_data_video_test");

    auto data = PoSDK::FactoryData::Create("data_video");
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(data->GetType(), "data_video");
    EXPECT_EQ(data->Details().coreTypeName, "VideoPaths");
    EXPECT_EQ(data->GetSupportedOutputTypes(), std::vector<std::string>({".vidlist"}));

    // Reject missing, empty, and bad magic files
    EXPECT_FALSE(data->Load((tmp.path / "missing.mov").string(), "mov"));
    const fs::path empty_mov = tmp.path / "empty.mov";
    WriteBytes(empty_mov, {});
    EXPECT_FALSE(data->Load(empty_mov.string(), "mov"));

    const fs::path bad_mov = tmp.path / "bad.MOV";
    WriteBytes(bad_mov, {'N', 'O', 'T', '_', 'A', '_', 'V', 'I', 'D', 'E', 'O', '!'});
    EXPECT_FALSE(data->Load(bad_mov.string(), "mov"));

    // Accept valid ISO-BMFF (.mov/.mp4/.m4v), RIFF (.avi), EBML (.mkv/.webm)
    // Both explicit file_type and default Load(path) auto-detection must succeed.
    const fs::path ok_mov = tmp.path / "b_clip.MOV";
    WriteBytes(ok_mov, {0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'q', 't', ' ', ' '});
    EXPECT_TRUE(data->Load(ok_mov.string(), "MOV"));
    EXPECT_TRUE(data->Load(ok_mov.string()));

    const fs::path ok_avi = tmp.path / "a_clip.avi";
    WriteBytes(ok_avi, {'R', 'I', 'F', 'F', 0x20, 0x00, 0x00, 0x00, 'A', 'V', 'I', ' '});
    EXPECT_TRUE(data->Load(ok_avi.string(), "avi"));

    const fs::path ok_mkv = tmp.path / "c_clip.webm";
    WriteBytes(ok_mkv, {0x1A, 0x45, 0xDF, 0xA3, 0x9F, 0x42, 0x86, 0x81});
    EXPECT_TRUE(data->Load(ok_mkv.string(), "webm"));

    // Folder loading (both explicit "folder" and default Load(dir)): sorted, skips bad.MOV
    EXPECT_TRUE(data->Load(tmp.path.string()));
    EXPECT_TRUE(data->Load(tmp.path.string(), "folder"));
    auto *vpaths = static_cast<PoSDK::types::VideoPaths *>(data->GetData());
    ASSERT_NE(vpaths, nullptr);
    ASSERT_EQ(vpaths->size(), 3u);
    EXPECT_EQ(fs::path((*vpaths)[0].video_path).filename().string(), "a_clip.avi");
    EXPECT_EQ(fs::path((*vpaths)[1].video_path).filename().string(), "b_clip.MOV");
    EXPECT_EQ(fs::path((*vpaths)[2].video_path).filename().string(), "c_clip.webm");

    // Save + load .vidlist round-trip
    (*vpaths)[1].valid = false;
    EXPECT_TRUE(data->Save(tmp.path.string(), "videos_copy", ".vidlist"));
    const fs::path vidlist_path = tmp.path / "videos_copy.vidlist";
    ASSERT_TRUE(fs::exists(vidlist_path));

    auto reloaded = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(reloaded->Load(vidlist_path.string(), "vidlist"));
    auto *re_vpaths = static_cast<PoSDK::types::VideoPaths *>(reloaded->GetData());
    ASSERT_EQ(re_vpaths->size(), 3u);
    EXPECT_TRUE((*re_vpaths)[0].valid);
    EXPECT_FALSE((*re_vpaths)[1].valid);
    EXPECT_TRUE((*re_vpaths)[2].valid);
}

TEST(MethodPoSDKVideoExtractorTest, FactoryRegistrationAndPorts)
{
    auto m = PoSDK::FactoryMethod::Create("posdk_video_extractor");
    ASSERT_NE(m, nullptr) << "Failed to create posdk_video_extractor";
    EXPECT_EQ(m->GetType(), "posdk_video_extractor");
    auto mp = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(m);
    ASSERT_NE(mp, nullptr);
    EXPECT_EQ(mp->GetInputTypes(), std::vector<std::string>({"data_video"}));
    EXPECT_EQ(mp->GetOutputTypes(), std::vector<std::string>({"data_images", "data_camera_models"}));
    EXPECT_FALSE(PoSDK::FactoryData::IsBuiltInType("data_video"));
    EXPECT_FALSE(PoSDK::FactoryMethod::IsBuiltInType("posdk_video_extractor"));
}

TEST(MethodPoSDKVideoExtractorTest, StrideMaxFramesSharpestAndCameraModels)
{
    TempDirGuard tmp("posdk_video_extractor_test");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    fs::path synth_mp4 = tmp.path / "synth.mp4";
    ASSERT_TRUE(CreateSyntheticVideo(synth_mp4, 12, 320, 240, 30.0, true));

    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(synth_mp4.string(), synth_mp4.extension().string()));

    // 1. frame_stride=1 (all 12 frames) via Build(vid_data)
    {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m, nullptr);
        m->SetMethodOption("frame_stride", "1");
        m->SetMethodOption("output_subdir", "stride1");
        m->SetMethodOption("default_fov_deg", "70.0");
        auto out = m->Build(vid_data);
        ASSERT_NE(out, nullptr);
        auto pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(out);
        ASSERT_NE(pkg, nullptr);
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(pkg->GetData("data_images"));
        auto cams = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(pkg->GetData("data_camera_models"));
        ASSERT_NE(imgs, nullptr);
        ASSERT_NE(cams, nullptr);
        EXPECT_EQ(imgs->size(), 12u);
        EXPECT_EQ(cams->GetNumCameras(), 1u);
        EXPECT_EQ(cams->GetViewCameraMappings().size(), 12u);
        ASSERT_NE((*cams)[0], nullptr);
        const auto &intr = (*cams)[0]->GetClassicIntrinsics();
        EXPECT_EQ(intr.GetWidth(), 320u);
        EXPECT_EQ(intr.GetHeight(), 240u);
        EXPECT_GT(intr.GetFx(), 200.0);
        EXPECT_TRUE(fs::exists(tmp.path / "stride1/frame_map.json"));
    }

    // 2. frame_stride=3 + sharpest_in_window=true -> 4 sharpest frames (raw_idx 1,4,7,10)
    {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m, nullptr);
        m->SetMethodOption("frame_stride", "3");
        m->SetMethodOption("sharpest_in_window", "true");
        m->SetMethodOption("output_subdir", "stride3_sharp");
        auto out = m->Build(vid_data);
        ASSERT_NE(out, nullptr);
        auto pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(out);
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(pkg->GetData("data_images"));
        ASSERT_NE(imgs, nullptr);
        EXPECT_EQ(imgs->size(), 4u);
        const std::string fmap = ReadText(tmp.path / "stride3_sharp/frame_map.json");
        EXPECT_NE(fmap.find("\"raw_idx\": 1"), std::string::npos);
        EXPECT_NE(fmap.find("\"raw_idx\": 4"), std::string::npos);
        EXPECT_NE(fmap.find("\"raw_idx\": 7"), std::string::npos);
        EXPECT_NE(fmap.find("\"raw_idx\": 10"), std::string::npos);
    }

    // 3. max_frames=4 with auto_stride_for_max_frames=true + video_path fallback + max_image_edge=160
    {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m, nullptr);
        m->SetMethodOption("frame_stride", "1");
        m->SetMethodOption("max_frames", "4");
        m->SetMethodOption("auto_stride_for_max_frames", "true");
        m->SetMethodOption("max_image_edge", "160");
        m->SetMethodOption("video_path", synth_mp4.string());
        m->SetMethodOption("output_subdir", "max4_scaled");
        auto out = m->Build(nullptr);
        ASSERT_NE(out, nullptr);
        auto pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(out);
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(pkg->GetData("data_images"));
        auto cams = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(pkg->GetData("data_camera_models"));
        ASSERT_NE(imgs, nullptr);
        ASSERT_NE(cams, nullptr);
        EXPECT_LE(imgs->size(), 4u);
        EXPECT_GE(imgs->size(), 3u);
        ASSERT_NE((*cams)[0], nullptr);
        EXPECT_EQ((*cams)[0]->GetClassicIntrinsics().GetWidth(), 160u);
        EXPECT_EQ((*cams)[0]->GetClassicIntrinsics().GetHeight(), 120u);
    }
}

TEST(MethodPoSDKVideoExtractorTest, RealIPhoneMovExifAndSamplingIfPresent)
{
    const fs::path mov_path = "/Users/caiqi/Downloads/IMG_3020.MOV";
    if (!fs::exists(mov_path))
        GTEST_SKIP() << "IMG_3020.MOV not present on this host";

    TempDirGuard tmp("posdk_img3020_test");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(mov_path.string(), "mov"));

    auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_video_extractor"));
    ASSERT_NE(m, nullptr);
    m->SetMethodOption("frame_stride", "60");
    m->SetMethodOption("preserve_timed_exif", "true");
    m->SetMethodOption("apply_display_transform", "true");
    m->SetMethodOption("output_subdir", "img3020_s60");
    auto out = m->Build(vid_data);
    ASSERT_NE(out, nullptr);
    auto pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(out);
    auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(pkg->GetData("data_images"));
    auto cams = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(pkg->GetData("data_camera_models"));
    ASSERT_NE(imgs, nullptr);
    ASSERT_NE(cams, nullptr);
    EXPECT_GE(imgs->size(), 10u);
    EXPECT_LE(imgs->size(), 15u);
    ASSERT_NE((*cams)[0], nullptr);
    EXPECT_EQ((*cams)[0]->GetClassicIntrinsics().GetWidth(), 1920u);
    EXPECT_EQ((*cams)[0]->GetClassicIntrinsics().GetHeight(), 1080u);
    EXPECT_GT((*cams)[0]->GetClassicIntrinsics().GetFx(), 650.0);
    EXPECT_LT((*cams)[0]->GetClassicIntrinsics().GetFx(), 800.0);
    const std::string fmap = ReadText(tmp.path / "img3020_s60/frame_map.json");
    EXPECT_NE(fmap.find("\"backend\": \"avfoundation\""), std::string::npos);
    EXPECT_NE(fmap.find("\"model\": \"iPhone 14\""), std::string::npos);

    // preserve_timed_exif=false + default_fov_deg=70.0 + time windowing
    auto m_fov = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_video_extractor"));
    ASSERT_NE(m_fov, nullptr);
    m_fov->SetMethodOption("frame_stride", "10");
    m_fov->SetMethodOption("start_time_sec", "1.0");
    m_fov->SetMethodOption("end_time_sec", "3.0");
    m_fov->SetMethodOption("preserve_timed_exif", "false");
    m_fov->SetMethodOption("default_fov_deg", "70.0");
    m_fov->SetMethodOption("output_subdir", "img3020_win_fov70");
    auto out_fov = m_fov->Build(vid_data);
    ASSERT_NE(out_fov, nullptr);
    auto pkg_fov = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(out_fov);
    auto imgs_fov = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(pkg_fov->GetData("data_images"));
    auto cams_fov = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(pkg_fov->GetData("data_camera_models"));
    ASSERT_NE(imgs_fov, nullptr);
    ASSERT_NE(cams_fov, nullptr);
    EXPECT_GE(imgs_fov->size(), 4u);
    EXPECT_LE(imgs_fov->size(), 8u);
    ASSERT_NE((*cams_fov)[0], nullptr);
    // tan(35 deg) = 0.7002075 -> fx = 960 / 0.7002075 = 1371.02
    EXPECT_NEAR((*cams_fov)[0]->GetClassicIntrinsics().GetFx(), 1371.02, 1.0);
}

TEST(MethodPoSDKVideoExtractorTest, OpenCVFallbackTargetFpsPngAndPerViewHeterogeneous)
{
    TempDirGuard tmp("posdk_video_opencv_test");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    // MJPG AVI forces OpenCV VideoCapture fallback on macOS (unsupported by AVFoundation)
    fs::path avi_path = tmp.path / "clip1.avi";
    {
        cv::VideoWriter writer;
        if (!writer.open(avi_path.string(), cv::VideoWriter::fourcc('M', 'J', 'P', 'G'), 30.0, cv::Size(320, 240), true)
            || !writer.isOpened())
        {
            GTEST_SKIP() << "OpenCV MJPG VideoWriter unavailable";
        }
        for (int i = 0; i < 15; ++i)
        {
            cv::Mat img(240, 320, CV_8UC3, cv::Scalar(20 + i * 5, 100, 180));
            cv::rectangle(img, cv::Rect(20 + i * 6, 40, 50, 50), cv::Scalar(255, 255, 255), cv::FILLED);
            writer.write(img);
        }
        writer.release();
    }

    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(avi_path.string()));

    auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_video_extractor"));
    ASSERT_NE(m, nullptr);
    m->SetMethodOption("target_fps", "10.0");
    m->SetMethodOption("image_format", "png");
    m->SetMethodOption("output_subdir", "avi_png");
    setenv("POSDK_VIDEO_EXTRACTOR_BACKEND", "opencv", 1);
    auto out = m->Build(vid_data);
    unsetenv("POSDK_VIDEO_EXTRACTOR_BACKEND");
    ASSERT_NE(out, nullptr);
    auto pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(out);
    auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(pkg->GetData("data_images"));
    ASSERT_NE(imgs, nullptr);
    EXPECT_GE(imgs->size(), 4u);
    EXPECT_LE(imgs->size(), 6u);
    EXPECT_EQ(fs::path((*imgs)[0].first).extension(), ".png");
    const std::string fmap = ReadText(tmp.path / "avi_png/frame_map.json");
    EXPECT_NE(fmap.find("\"backend\": \"opencv\""), std::string::npos);

    // Heterogeneous resolution folder -> per-view CameraModels
    fs::path dir_multi = tmp.path / "multi";
    fs::create_directories(dir_multi);
    fs::path clip_a = dir_multi / "01_a.mp4";
    fs::path clip_b = dir_multi / "02_b.mp4";
    ASSERT_TRUE(CreateSyntheticVideo(clip_a, 2, 320, 240, 30.0, false));
    ASSERT_TRUE(CreateSyntheticVideo(clip_b, 2, 160, 120, 30.0, false));

    auto multi_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(multi_data->Load(dir_multi.string()));
    auto m2 = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_video_extractor"));
    ASSERT_NE(m2, nullptr);
    m2->SetMethodOption("frame_stride", "2");
    m2->SetMethodOption("output_subdir", "multi_out");
    auto out2 = m2->Build(multi_data);
    ASSERT_NE(out2, nullptr);
    auto pkg2 = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(out2);
    auto imgs2 = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(pkg2->GetData("data_images"));
    auto cams2 = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(pkg2->GetData("data_camera_models"));
    ASSERT_NE(imgs2, nullptr);
    ASSERT_NE(cams2, nullptr);
    EXPECT_EQ(imgs2->size(), 2u);
    EXPECT_EQ(cams2->GetNumCameras(), 2u);
}

TEST(MethodPoSDKVideoExtractorTest, DefaultsAndQuickTimeFocalExifPreservation)
{
    TempDirGuard tmp("posdk_video_defaults_test");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    auto m_def = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_video_extractor"));
    ASSERT_NE(m_def, nullptr);
    EXPECT_EQ(m_def->GetOptionAsInt("frame_stride", 0), 1);
    EXPECT_DOUBLE_EQ(m_def->GetOptionAsDouble("target_fps", -1.0), 0.0);
    EXPECT_EQ(m_def->GetOptionAsInt("max_frames", -1), 0);
    EXPECT_TRUE(m_def->GetOptionAsBool("preserve_timed_exif", false));

    // Synthetic video without Apple/lens metadata should not get fake make="Apple"
    fs::path synth_mp4 = tmp.path / "no_meta.mp4";
    ASSERT_TRUE(CreateSyntheticVideo(synth_mp4, 4, 320, 240, 30.0, false));
    auto v_synth = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(v_synth->Load(synth_mp4.string(), "mp4"));
    m_def->SetMethodOption("output_subdir", "no_meta_out");
    auto out_s = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m_def->Build(v_synth));
    ASSERT_NE(out_s, nullptr);
    auto cams_s = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(out_s->GetData("data_camera_models"));
    ASSERT_NE(cams_s, nullptr);
    EXPECT_TRUE((*cams_s)[0]->GetCameraMake().empty());
    const std::string fmap_s = ReadText(tmp.path / "no_meta_out/frame_map.json");
    EXPECT_NE(fmap_s.find("frame_000000.jpg"), std::string::npos);

#ifdef __APPLE__
    const fs::path mov_13 = "/Users/caiqi/Downloads/IMG_3028.MOV";
    if (fs::exists(mov_13))
    {
        auto v_13 = PoSDK::FactoryData::Create("data_video");
        ASSERT_TRUE(v_13->Load(mov_13.string(), "mov"));
        auto m_png = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m_png, nullptr);
        m_png->SetMethodOption("frame_stride", "60");
        m_png->SetMethodOption("max_frames", "3");
        m_png->SetMethodOption("image_format", "png");
        m_png->SetMethodOption("preserve_timed_exif", "true");
        m_png->SetMethodOption("output_subdir", "img3028_png_exif");
        auto pkg_13 = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m_png->Build(v_13));
        ASSERT_NE(pkg_13, nullptr);
        auto cams_13 = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(pkg_13->GetData("data_camera_models"));
        ASSERT_NE(cams_13, nullptr);
        // 13mm ultra-wide (~1.04x live-photo zoom -> ~722px) on 1920px wide
        EXPECT_GT((*cams_13)[0]->GetClassicIntrinsics().GetFx(), 680.0);
        EXPECT_LT((*cams_13)[0]->GetClassicIntrinsics().GetFx(), 760.0);
        const std::string fmap_13 = ReadText(tmp.path / "img3028_png_exif/frame_map.json");
        EXPECT_NE(fmap_13.find("frame_000000.png"), std::string::npos);
    }

    const fs::path mov_25 = "/Users/caiqi/Downloads/IMG_1011.MOV";
    if (fs::exists(mov_25))
    {
        auto v_25 = PoSDK::FactoryData::Create("data_video");
        ASSERT_TRUE(v_25->Load(mov_25.string(), "mov"));
        auto m_25 = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m_25, nullptr);
        m_25->SetMethodOption("frame_stride", "60");
        m_25->SetMethodOption("max_frames", "3");
        m_25->SetMethodOption("preserve_timed_exif", "true");
        m_25->SetMethodOption("output_subdir", "img1011_25mm_exif");
        auto pkg_25 = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m_25->Build(v_25));
        ASSERT_NE(pkg_25, nullptr);
        auto cams_25 = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(pkg_25->GetData("data_camera_models"));
        ASSERT_NE(cams_25, nullptr);
        // QuickTime already reports 25mm equiv (1x main lens, ~1333px on 1920px height);
        // must NOT double-multiply by live-photo-info 1.94x zoom (~2581px).
        EXPECT_GT((*cams_25)[0]->GetClassicIntrinsics().GetFx(), 1250.0);
        EXPECT_LT((*cams_25)[0]->GetClassicIntrinsics().GetFx(), 1450.0);
    }

    const fs::path mp4_vid = "/Users/caiqi/Downloads/VID_20261216_215705.mp4";
    if (fs::exists(mp4_vid))
    {
        auto v_vid = PoSDK::FactoryData::Create("data_video");
        ASSERT_TRUE(v_vid->Load(mp4_vid.string(), "mp4"));
        auto m_vid = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m_vid, nullptr);
        m_vid->SetMethodOption("end_time_sec", "0.5");
        m_vid->SetMethodOption("max_frames", "3");
        m_vid->SetMethodOption("output_subdir", "vid20261216_head");
        auto pkg_vid = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m_vid->Build(v_vid));
        ASSERT_NE(pkg_vid, nullptr);
        auto cams_vid = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(pkg_vid->GetData("data_camera_models"));
        ASSERT_NE(cams_vid, nullptr);
        EXPECT_TRUE((*cams_vid)[0]->GetCameraMake().empty());
    }
#endif
}
