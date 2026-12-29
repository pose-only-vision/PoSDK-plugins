#include <gtest/gtest.h>
#include <po_core.hpp>
#include <po_core/output_directory_manager.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include "smart_keyframe_selector.hpp"
#include "video_frame_utils.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <queue>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    bool g_has_two_view_plugins = false;
    bool g_has_full_sfm_plugins = false;

    fs::path FindOptionalMethodPlugin(const char *env_var, const std::string &filename)
    {
        if (const char *env_p = std::getenv(env_var); env_p && env_p[0] != '\0')
        {
            fs::path p(env_p);
            if (fs::exists(p)) return p;
        }
        const std::vector<fs::path> search_dirs = {
            "/Users/caiqi/Documents/PoMVG/PoSDK_github/build/gui-m1-tests/output/plugins/methods",
            "/Users/caiqi/Documents/PoMVG/PoSDK_github/build/debug/output/plugins/methods",
        };
        for (const auto &d : search_dirs)
        {
            fs::path p = d / filename;
            if (fs::exists(p)) return p;
        }
        return {};
    }

    fs::path FindOptionalDataPlugin(const char *env_var, const std::string &filename)
    {
        if (const char *env_p = std::getenv(env_var); env_p && env_p[0] != '\0')
        {
            fs::path p(env_p);
            if (fs::exists(p)) return p;
        }
        const std::vector<fs::path> search_dirs = {
            "/Users/caiqi/Documents/PoMVG/PoSDK_github/build/gui-m1-tests/output/plugins/data",
            "/Users/caiqi/Documents/PoMVG/PoSDK_github/build/debug/output/plugins/data",
        };
        for (const auto &d : search_dirs)
        {
            fs::path p = d / filename;
            if (fs::exists(p)) return p;
        }
        return {};
    }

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
            const fs::path tv_p = FindOptionalMethodPlugin(
                "POSDK_TWO_VIEW_PLUGIN_PATH", "posdk_plugin_two_view_estimator.dylib");
            const fs::path pl_p = FindOptionalMethodPlugin(
                "POSDK_POSELIB_PLUGIN_PATH", "posdk_plugin_poselib_model_estimator.dylib");
            const fs::path cv_p = FindOptionalMethodPlugin(
                "POSDK_OPENCV_TWOVIEW_PLUGIN_PATH", "posdk_plugin_opencv_two_view_estimator.dylib");
            if (!tv_p.empty() && !pl_p.empty())
            {
                methods["two_view_estimator"] = tv_p.string();
                methods["poselib_model_estimator"] = pl_p.string();
                if (!cv_p.empty())
                    methods["opencv_two_view_estimator"] = cv_p.string();
                g_has_two_view_plugins = true;
            }
            const fs::path ra_p = FindOptionalMethodPlugin(
                "POSDK_RA_PLUGIN_PATH", "posdk_plugin_method_rotation_averaging.dylib");
            const fs::path rac_p = FindOptionalMethodPlugin(
                "POSDK_RA_CHATTERJEE_PLUGIN_PATH", "posdk_plugin_method_rotation_averaging_chatterjee.dylib");
            const fs::path fresh_p = FindOptionalMethodPlugin(
                "POSDK_FRESH_PLUGIN_PATH", "posdk_plugin_robust_track_establishment.dylib");
            const fs::path har_p = FindOptionalMethodPlugin(
                "POSDK_HAR_PLUGIN_PATH", "posdk_plugin_hierarchical_analytical_reconstruction.dylib");
            const fs::path drq_p = FindOptionalDataPlugin(
                "POSDK_RECON_QUALITY_DATA_PLUGIN_PATH", "posdk_plugin_data_reconstruction_quality.dylib");
            if (g_has_two_view_plugins && !ra_p.empty() && !rac_p.empty() && !fresh_p.empty() && !har_p.empty())
            {
                methods["method_rotation_averaging"] = ra_p.string();
                methods["method_rotation_averaging_chatterjee"] = rac_p.string();
                methods["robust_track_establishment"] = fresh_p.string();
                methods["hierarchical_analytical_reconstruction"] = har_p.string();
                if (!drq_p.empty())
                    data["data_reconstruction_quality"] = drq_p.string();
                g_has_full_sfm_plugins = true;
            }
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

namespace
{
    bool CreateMultiDepthParallaxVideo(
        fs::path &out_path,
        int num_frames,
        int w,
        int h,
        double fps,
        bool inject_blur_pattern,
        int blackout_frame_idx)
    {
        cv::VideoWriter writer;
        const int fourccs[] = {
            cv::VideoWriter::fourcc('a', 'v', 'c', '1'),
            cv::VideoWriter::fourcc('m', 'p', '4', 'v'),
            cv::VideoWriter::fourcc('M', 'J', 'P', 'G')
        };
        const char *exts[] = {".mp4", ".mp4", ".avi"};
        for (int k = 0; k < 3; ++k)
        {
            fs::path p = out_path;
            p.replace_extension(exts[k]);
            if (writer.open(p.string(), fourccs[k], fps, cv::Size(w, h), true) && writer.isOpened())
            {
                out_path = p;
                break;
            }
        }
        if (!writer.isOpened())
            return false;

        for (int i = 0; i < num_frames; ++i)
        {
            if (blackout_frame_idx >= 0 && i == blackout_frame_idx)
            {
                cv::Mat black(h, w, CV_8UC3, cv::Scalar(0, 0, 0));
                writer.write(black);
                continue;
            }

            cv::Mat img(h, w, CV_8UC3, cv::Scalar(35, 40, 45));
            // Background layer moving slowly (+1.5 px/frame horizontally)
            const int bg_dx = static_cast<int>(std::llround(i * 1.5));
            for (int r = 0; r < h; r += 24)
            {
                for (int c = -64; c < w + 64; c += 24)
                {
                    if (((r / 24) + ((c + 64) / 24)) % 2 == 0)
                    {
                        cv::rectangle(img, cv::Rect(c + (bg_dx % 48), r, 16, 16),
                                      cv::Scalar(160, 165, 170), cv::FILLED);
                    }
                }
            }
            // Foreground textured layer covering ~35% of frame moving faster (+5.5 px/frame)
            // -> creates strong non-homography 3D depth parallax against the slow background!
            const int fg_dx = static_cast<int>(std::llround(i * 5.5));
            const int fg_dy = static_cast<int>(std::llround(i * 1.5));
            for (int r = h / 2; r < h; r += 20)
            {
                for (int c = -w; c < w * 2; c += 20)
                {
                    const int x = c + fg_dx;
                    const int y = r + (fg_dy % 40) - 20;
                    if (x < -20 || x >= w || y < h / 2 || y >= h)
                        continue;
                    if (((r / 20) + ((c + w) / 20)) % 2 == 0)
                    {
                        cv::rectangle(img, cv::Rect(x, y, 14, 14), cv::Scalar(30, 195, 240), cv::FILLED);
                        cv::rectangle(img, cv::Rect(x + 3, y + 3, 6, 6), cv::Scalar(20, 20, 20), cv::FILLED);
                    }
                }
            }

            if (inject_blur_pattern && (i % 5 != 2) && i > 0)
            {
                cv::GaussianBlur(img, img, cv::Size(13, 13), 4.0);
            }
            writer.write(img);
        }
        writer.release();
        return fs::exists(out_path) && fs::file_size(out_path) > 0;
    }

    int CountOccurrences(const std::string &haystack, const std::string &needle)
    {
        int cnt = 0;
        std::size_t pos = 0;
        while ((pos = haystack.find(needle, pos)) != std::string::npos)
        {
            ++cnt;
            pos += needle.size();
        }
        return cnt;
    }
} // namespace

TEST(MethodPoSDKVideoExtractorTest, SmartKeyframePresetsParallaxBacktrackAndStatic)
{
    TempDirGuard tmp("posdk_smart_kf_test");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    // 1. Multi-depth parallax video (45 frames) with dense/balanced/compact presets
    fs::path par_vid = tmp.path / "parallax.mp4";
    ASSERT_TRUE(CreateMultiDepthParallaxVideo(par_vid, 45, 320, 240, 30.0, false, -1));
    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(par_vid.string()));

    auto run_preset = [&](const std::string &preset, const std::string &subdir, bool force_opencv) -> std::pair<std::size_t, std::string> {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        EXPECT_NE(m, nullptr);
        m->SetMethodOption("sampling_mode", "smart_keyframe");
        m->SetMethodOption("keyframe_preset", preset);
        m->SetMethodOption("output_subdir", subdir);
        if (force_opencv) setenv("POSDK_VIDEO_EXTRACTOR_BACKEND", "opencv", 1);
        auto out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m->Build(vid_data));
        if (force_opencv) unsetenv("POSDK_VIDEO_EXTRACTOR_BACKEND");
        EXPECT_NE(out, nullptr);
        if (!out) return {0, ""};
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out->GetData("data_images"));
        const std::string fmap = ReadText(tmp.path / subdir / "frame_map.json");
        return {imgs ? imgs->size() : 0U, fmap};
    };

    const auto [n_dense, fmap_dense] = run_preset("dense", "kf_dense", false);
    const auto [n_bal, fmap_bal] = run_preset("balanced", "kf_balanced", false);
    const auto [n_comp, fmap_comp] = run_preset("compact", "kf_compact", false);
    const auto [n_ocv, fmap_ocv] = run_preset("balanced", "kf_ocv", true);

    EXPECT_GT(n_dense, 2u);
    EXPECT_LT(n_dense, 45u);
    EXPECT_GE(n_dense, n_bal);
    EXPECT_GE(n_bal, n_comp);
    EXPECT_GE(n_comp, 2u);
    EXPECT_GE(n_ocv, 2u);
    EXPECT_LT(n_ocv, 45u);

    // Check required frame_map.json fields and translation classification
    EXPECT_NE(fmap_bal.find("\"sampling_mode\": \"smart_keyframe\""), std::string::npos);
    EXPECT_NE(fmap_bal.find("\"keyframe_preset\": \"balanced\""), std::string::npos);
    EXPECT_NE(fmap_bal.find("\"parallax_px\":"), std::string::npos);
    EXPECT_NE(fmap_bal.find("\"overlap_ratio\":"), std::string::npos);
    EXPECT_NE(fmap_bal.find("\"motion_type\": \"translation\""), std::string::npos);
    EXPECT_NE(fmap_ocv.find("\"backend\": \"opencv\""), std::string::npos);
    EXPECT_NE(fmap_ocv.find("\"motion_type\":"), std::string::npos);

    // 2. Sudden blackout at frame 12 -> backtrack guard must emit a safe frame before blackout
    fs::path blk_vid = tmp.path / "blackout.mp4";
    ASSERT_TRUE(CreateMultiDepthParallaxVideo(blk_vid, 24, 320, 240, 30.0, false, 12));
    auto blk_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(blk_data->Load(blk_vid.string()));
    {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m, nullptr);
        m->SetMethodOption("sampling_mode", "smart_keyframe");
        m->SetMethodOption("keyframe_preset", "compact");
        m->SetMethodOption("output_subdir", "kf_blackout");
        auto out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m->Build(blk_data));
        ASSERT_NE(out, nullptr);
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out->GetData("data_images"));
        ASSERT_NE(imgs, nullptr);
        EXPECT_GE(imgs->size(), 3u);
        const std::string fmap = ReadText(tmp.path / "kf_blackout/frame_map.json");
        EXPECT_GE(CountOccurrences(fmap, "\"motion_type\": \"safety_anchor\""), 2);
    }

    // 3. Static clip (20 identical frames): all -> 20 frames, smart_keyframe -> 1 frame
    fs::path static_vid = tmp.path / "static.mp4";
    {
        cv::VideoWriter writer;
        ASSERT_TRUE(writer.open(static_vid.string(), cv::VideoWriter::fourcc('a', 'v', 'c', '1'),
                                30.0, cv::Size(320, 240), true) ||
                    writer.open(static_vid.string(), cv::VideoWriter::fourcc('m', 'p', '4', 'v'),
                                30.0, cv::Size(320, 240), true));
        cv::Mat img(240, 320, CV_8UC3, cv::Scalar(40, 40, 40));
        for (int r = 0; r < 240; r += 20)
            for (int c = 0; c < 320; c += 20)
                if (((r / 20) + (c / 20)) % 2 == 0)
                    cv::rectangle(img, cv::Rect(c, r, 14, 14), cv::Scalar(220, 220, 220), cv::FILLED);
        for (int i = 0; i < 20; ++i)
            writer.write(img);
        writer.release();
    }
    auto static_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(static_data->Load(static_vid.string()));
    {
        auto m_all = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        m_all->SetMethodOption("sampling_mode", "all");
        m_all->SetMethodOption("output_subdir", "static_all");
        auto out_all = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m_all->Build(static_data));
        ASSERT_NE(out_all, nullptr);
        auto imgs_all = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out_all->GetData("data_images"));
        EXPECT_EQ(imgs_all->size(), 20u);

        auto m_kf = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        m_kf->SetMethodOption("sampling_mode", "smart_keyframe");
        m_kf->SetMethodOption("keyframe_preset", "balanced");
        m_kf->SetMethodOption("output_subdir", "static_kf");
        auto out_kf = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m_kf->Build(static_data));
        ASSERT_NE(out_kf, nullptr);
        auto imgs_kf = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out_kf->GetData("data_images"));
        EXPECT_EQ(imgs_kf->size(), 1u);
    }
}

TEST(MethodPoSDKVideoExtractorTest, SmartKeyframeRealIPhoneMovComparisonIfPresent)
{
    const fs::path mov_path = "/Users/caiqi/Downloads/IMG_3020.MOV";
    if (!fs::exists(mov_path))
        GTEST_SKIP() << "IMG_3020.MOV not present on this host";

    TempDirGuard tmp("posdk_img3020_smart_kf");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(mov_path.string(), "mov"));

    auto run_mode = [&](const std::string &mode, const std::string &preset, const std::string &subdir)
        -> std::pair<std::size_t, std::string>
    {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        EXPECT_NE(m, nullptr);
        m->SetMethodOption("sampling_mode", mode);
        m->SetMethodOption("keyframe_preset", preset);
        m->SetMethodOption("start_time_sec", "0.0");
        m->SetMethodOption("end_time_sec", "5.0");
        m->SetMethodOption("output_subdir", subdir);
        auto out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m->Build(vid_data));
        EXPECT_NE(out, nullptr);
        if (!out) return {0, ""};
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out->GetData("data_images"));
        return {imgs ? imgs->size() : 0U, ReadText(tmp.path / subdir / "frame_map.json")};
    };

    const auto [n_all, fmap_all] = run_mode("all", "balanced", "mov_all");
    const auto [n_dense, fmap_dense] = run_mode("smart_keyframe", "dense", "mov_dense");
    const auto [n_bal, fmap_bal] = run_mode("smart_keyframe", "balanced", "mov_balanced");
    const auto [n_comp, fmap_comp] = run_mode("smart_keyframe", "compact", "mov_compact");

    EXPECT_GT(n_all, 100u);
    EXPECT_LT(n_dense, n_all);
    EXPECT_GE(n_dense, n_bal);
    EXPECT_GE(n_bal, n_comp);
    EXPECT_GE(n_comp, 3u);

    EXPECT_NE(fmap_bal.find("\"sampling_mode\": \"smart_keyframe\""), std::string::npos);
    EXPECT_NE(fmap_bal.find("\"parallax_px\":"), std::string::npos);
    EXPECT_NE(fmap_bal.find("\"overlap_ratio\":"), std::string::npos);
    const int n_trans = CountOccurrences(fmap_bal, "\"motion_type\": \"translation\"");
    const int n_rot = CountOccurrences(fmap_bal, "\"motion_type\": \"rotation_bridge\"");
    const int n_safe = CountOccurrences(fmap_bal, "\"motion_type\": \"safety_anchor\"");
    EXPECT_EQ(static_cast<std::size_t>(n_trans + n_rot + n_safe), n_bal);

    std::cout << "[IMG_3020.MOV 5s benchmark] all=" << n_all
              << " dense=" << n_dense
              << " balanced=" << n_bal << " (trans=" << n_trans << ", rot=" << n_rot << ", safe=" << n_safe << ")"
              << " compact=" << n_comp << std::endl;
}

TEST(MethodPoSDKVideoExtractorTest, SmartKeyframePureRotationMidWindowBlackoutAndUniform)
{
    TempDirGuard tmp("posdk_smart_kf_rot_replay");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    // 1. Pure-rotation-equivalent planar pan (exact 2D homography, zero 3D parallax):
    //    must trigger rotation_bridge keyframes without misclassifying as translation.
    fs::path rot_vid = tmp.path / "pure_rot.mp4";
    {
        const int w = 320, h = 240, n_frames = 36, step = 10;
        cv::Mat canvas(h + 40, w + n_frames * step + 40, CV_8UC3, cv::Scalar(35, 40, 45));
        cv::RNG rng(424242);
        for (int k = 0; k < 500; ++k)
        {
            const int x = rng.uniform(5, canvas.cols - 40);
            const int y = rng.uniform(5, canvas.rows - 40);
            const int s = rng.uniform(10, 32);
            const cv::Scalar col(rng.uniform(40, 240), rng.uniform(40, 240), rng.uniform(40, 240));
            cv::rectangle(canvas, cv::Rect(x, y, s, s), col, cv::FILLED);
            cv::rectangle(canvas, cv::Rect(x + 2, y + 2, s - 4, s - 4), cv::Scalar(15, 15, 15), 1);
        }
        cv::VideoWriter writer;
        ASSERT_TRUE(writer.open(rot_vid.string(), cv::VideoWriter::fourcc('a', 'v', 'c', '1'),
                                30.0, cv::Size(w, h), true) ||
                    writer.open(rot_vid.string(), cv::VideoWriter::fourcc('m', 'p', '4', 'v'),
                                30.0, cv::Size(w, h), true));
        for (int i = 0; i < n_frames; ++i)
        {
            cv::Mat crop = canvas(cv::Rect(16 + i * step, 16, w, h));
            writer.write(crop);
        }
        writer.release();
    }
    auto rot_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(rot_data->Load(rot_vid.string()));

    {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m, nullptr);
        m->SetMethodOption("sampling_mode", "smart_keyframe");
        m->SetMethodOption("keyframe_preset", "balanced");
        m->SetMethodOption("output_subdir", "pure_rot_kf");
        auto out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m->Build(rot_data));
        ASSERT_NE(out, nullptr);
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out->GetData("data_images"));
        ASSERT_NE(imgs, nullptr);
        EXPECT_GE(imgs->size(), 4u);
        EXPECT_LT(imgs->size(), 36u);
        const std::string fmap = ReadText(tmp.path / "pure_rot_kf/frame_map.json");
        EXPECT_GE(CountOccurrences(fmap, "\"motion_type\": \"rotation_bridge\""), 2)
            << "Pure planar/rotation pan should emit rotation_bridge keyframes";
    }

    // 2. Explicit sampling_mode=uniform with frame_stride=4
    {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m, nullptr);
        m->SetMethodOption("sampling_mode", "uniform");
        m->SetMethodOption("frame_stride", "4");
        m->SetMethodOption("output_subdir", "rot_uniform");
        auto out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m->Build(rot_data));
        ASSERT_NE(out, nullptr);
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out->GetData("data_images"));
        ASSERT_NE(imgs, nullptr);
        EXPECT_EQ(imgs->size(), 9u);
        const std::string fmap = ReadText(tmp.path / "rot_uniform/frame_map.json");
        EXPECT_NE(fmap.find("\"sampling_mode\": \"uniform\""), std::string::npos);
    }

    // 3. Mid-sharpness-window blackout replay:
    //    Trigger a 5-frame sharpness window where window[0] is crisp, window[1..2] are
    //    blurred, and frame right after window[1] is a blackout -> replay worklist must
    //    preserve continuity without dropping the safe frame or crashing.
    fs::path mid_blk = tmp.path / "mid_win_blackout.mp4";
    ASSERT_TRUE(CreateMultiDepthParallaxVideo(mid_blk, 28, 320, 240, 30.0, true, 10));
    auto blk_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(blk_data->Load(mid_blk.string()));
    {
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m, nullptr);
        m->SetMethodOption("sampling_mode", "smart_keyframe");
        m->SetMethodOption("keyframe_preset", "dense");
        m->SetMethodOption("kf_sharpness_window", "5");
        m->SetMethodOption("output_subdir", "mid_blk_kf");
        auto out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m->Build(blk_data));
        ASSERT_NE(out, nullptr);
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out->GetData("data_images"));
        ASSERT_NE(imgs, nullptr);
        EXPECT_GE(imgs->size(), 4u);
        EXPECT_LT(imgs->size(), 28u);
    }

#ifdef __APPLE__
    // 4. Real rotated portrait iPhone video (IMG_1011.MOV) with max_image_edge=640
    const fs::path mov_portrait = "/Users/caiqi/Downloads/IMG_1011.MOV";
    if (fs::exists(mov_portrait))
    {
        auto v_port = PoSDK::FactoryData::Create("data_video");
        ASSERT_TRUE(v_port->Load(mov_portrait.string(), "mov"));
        auto m = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(m, nullptr);
        m->SetMethodOption("sampling_mode", "smart_keyframe");
        m->SetMethodOption("keyframe_preset", "balanced");
        m->SetMethodOption("end_time_sec", "4.0");
        m->SetMethodOption("max_image_edge", "640");
        m->SetMethodOption("apply_display_transform", "true");
        m->SetMethodOption("output_subdir", "img1011_portrait_kf");
        auto out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(m->Build(v_port));
        ASSERT_NE(out, nullptr);
        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out->GetData("data_images"));
        auto cams = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(out->GetData("data_camera_models"));
        ASSERT_NE(imgs, nullptr);
        ASSERT_NE(cams, nullptr);
        EXPECT_GE(imgs->size(), 3u);
        ASSERT_NE((*cams)[0], nullptr);
        EXPECT_LT((*cams)[0]->GetClassicIntrinsics().GetWidth(),
                  (*cams)[0]->GetClassicIntrinsics().GetHeight());
        EXPECT_EQ((*cams)[0]->GetClassicIntrinsics().GetHeight(), 640u);
        const std::string fmap = ReadText(tmp.path / "img1011_portrait_kf/frame_map.json");
        EXPECT_NE(fmap.find("\"rotation_cw_deg\": 90"), std::string::npos);
    }
#endif
}

namespace
{
    bool CheckGraphConnected(
        const std::map<PoSDK::types::ViewId, std::vector<PoSDK::types::ViewId>> &adj,
        PoSDK::types::ViewId src,
        PoSDK::types::ViewId dst)
    {
        if (src == dst) return true;
        std::set<PoSDK::types::ViewId> vis;
        std::queue<PoSDK::types::ViewId> q;
        q.push(src);
        vis.insert(src);
        while (!q.empty())
        {
            const auto u = q.front();
            q.pop();
            if (u == dst) return true;
            auto it = adj.find(u);
            if (it == adj.end()) continue;
            for (auto v : it->second)
            {
                if (vis.insert(v).second) q.push(v);
            }
        }
        return false;
    }

    int CountJsonKeyOccurrences(const std::string &text, const std::string &needle)
    {
        int cnt = 0;
        std::size_t pos = 0;
        while ((pos = text.find(needle, pos)) != std::string::npos)
        {
            ++cnt;
            pos += needle.size();
        }
        return cnt;
    }

    int CountJsonIntArrayItems(const std::string &text, const std::string &key)
    {
        const std::string token = "\"" + key + "\": [";
        const std::size_t p = text.find(token);
        if (p == std::string::npos) return 0;
        const std::size_t s = p + token.size();
        const std::size_t e = text.find(']', s);
        if (e == std::string::npos) return 0;
        std::string inner = text.substr(s, e - s);
        bool any_digit = false;
        int commas = 0;
        for (char c : inner)
        {
            if (c >= '0' && c <= '9') any_digit = true;
            if (c == ',') ++commas;
        }
        return any_digit ? (commas + 1) : 0;
    }

    std::shared_ptr<PoSDK::Interface::MethodPreset> CreateConfiguredTwoViewEstimator()
    {
        auto tv = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("two_view_estimator"));
        if (!tv) return nullptr;
        tv->SetMethodOption("estimator", "poselib_model_estimator");
        tv->SetMethodOption("child_option_policy", "legacy");
        tv->SetMethodOption("algorithm", "relpose_5pt_ransac");
        tv->SetMethodOption("ransac_threshold", "2.0");
        tv->SetMethodOption("post_ransac_inlier_recount", "poselib");
        tv->SetMethodOption("post_ransac_recount_threshold_px", "2.0");
        tv->SetMethodOption("fixed_intrinsics", "true");
        tv->SetMethodOption("min_num_required_pairs", "15");
        tv->SetMethodOption("min_geometric_inliers", "15");
        tv->SetMethodOption("min_inlier_ratio", "0.20");
        tv->SetMethodOption("enable_rotation_graph_filter", "false");
        tv->SetMethodOption("enable_pair_scheduler", "false");
        tv->SetMethodOption("enable_refine", "false");
        tv->SetMethodOption("num_threads", "4");
        return tv;
    }
} // namespace

TEST(MethodPoSDKVideoExtractorTest, EndToEndVideoBridgeRescueAndDownstreamTwoViewCameraSync)
{
    TempDirGuard tmp("posdk_e2e_bridge_twoview");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    // Build a 30-frame 3D multi-depth textured translating scene (640x480):
    // background shifts 46 px/frame, foreground patches shift 58 px/frame -> genuine 3D parallax!
    // frame_stride=14 picks raw 0, 14, 28 (644..812 px jump > 640 px width -> zero direct overlap),
    // forcing Stage-2 bridge rescue to append bridge views >= 3 while video_extractor's
    // data_camera_models bypasses posdk_preprocessor directly into two_view_estimator!
    fs::path pan_vid = tmp.path / "fast_pan.avi";
    {
        const int w = 640, h = 480, n_frames = 30;
        const int bg_step = 46, fg_step = 58;
        cv::Mat bg_canvas(h + 64, w + n_frames * bg_step + 64, CV_8UC3, cv::Scalar(38, 42, 46));
        cv::RNG rng(20261229);
        for (int k = 0; k < 900; ++k)
        {
            const int x = rng.uniform(10, bg_canvas.cols - 60);
            const int y = rng.uniform(10, bg_canvas.rows - 60);
            const int s = rng.uniform(14, 48);
            const cv::Scalar col(rng.uniform(30, 245), rng.uniform(30, 245), rng.uniform(30, 245));
            if (k % 3 == 0)
            {
                cv::rectangle(bg_canvas, cv::Rect(x, y, s, s), col, cv::FILLED);
                cv::rectangle(bg_canvas, cv::Rect(x + 3, y + 3, s - 6, s - 6), cv::Scalar(15, 15, 15), 2);
            }
            else if (k % 3 == 1)
            {
                cv::circle(bg_canvas, cv::Point(x + s / 2, y + s / 2), s / 2, col, cv::FILLED);
                cv::line(bg_canvas, cv::Point(x, y), cv::Point(x + s, y + s), cv::Scalar(240, 240, 240), 2);
            }
            else
            {
                cv::putText(bg_canvas, std::to_string(k), cv::Point(x, y + 22),
                            cv::FONT_HERSHEY_SIMPLEX, 0.55, col, 2);
            }
        }
        struct FgObj { int x0; int y0; int s; cv::Scalar col; };
        std::vector<FgObj> fg_objs;
        for (int k = 0; k < 180; ++k)
        {
            fg_objs.push_back({
                rng.uniform(20, w + n_frames * fg_step - 40),
                rng.uniform(20, h - 60),
                rng.uniform(20, 44),
                cv::Scalar(rng.uniform(60, 255), rng.uniform(60, 255), rng.uniform(60, 255))
            });
        }
        cv::VideoWriter writer;
        ASSERT_TRUE(writer.open(pan_vid.string(), cv::VideoWriter::fourcc('M', 'J', 'P', 'G'),
                                30.0, cv::Size(w, h), true));
        for (int i = 0; i < n_frames; ++i)
        {
            cv::Mat frame = bg_canvas(cv::Rect(16 + i * bg_step, 16, w, h)).clone();
            for (const auto &obj : fg_objs)
            {
                const int fx = obj.x0 - i * fg_step;
                if (fx >= 0 && fx + obj.s < w)
                {
                    cv::rectangle(frame, cv::Rect(fx, obj.y0, obj.s, obj.s), obj.col, cv::FILLED);
                    cv::line(frame, cv::Point(fx, obj.y0), cv::Point(fx + obj.s, obj.y0 + obj.s),
                             cv::Scalar(10, 10, 10), 2);
                    cv::line(frame, cv::Point(fx + obj.s, obj.y0), cv::Point(fx, obj.y0 + obj.s),
                             cv::Scalar(250, 250, 250), 2);
                }
            }
            writer.write(frame);
        }
        writer.release();
    }

    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(pan_vid.string()));

    // Stage 1: Video Extractor
    auto ve = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_video_extractor"));
    ASSERT_NE(ve, nullptr);
    ve->SetMethodOption("sampling_mode", "uniform");
    ve->SetMethodOption("frame_stride", "14");
    ve->SetMethodOption("default_fov_deg", "60.0");
    ve->SetMethodOption("output_subdir", "e2e_bridge_frames");
    auto ve_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(ve->Build(vid_data));
    ASSERT_NE(ve_out, nullptr);

    auto images_data = ve_out->GetData("data_images");
    auto cameras_data = ve_out->GetData("data_camera_models");
    ASSERT_NE(images_data, nullptr);
    ASSERT_NE(cameras_data, nullptr);
    auto imgs_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(images_data);
    auto cams_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(cameras_data);
    ASSERT_EQ(imgs_ptr->size(), 3u);
    ASSERT_EQ(cams_ptr->GetViewCameraMappings().size(), 3u);

    // Take an unregistered deep copy BEFORE preprocessor runs to also prove TwoViewEstimator's
    // out-of-process / CopyData JSON fallback repairs missing bridge cameras automatically.
    auto cameras_copy_before_rescue = cameras_data->CopyData();
    ASSERT_NE(cameras_copy_before_rescue, nullptr);
    auto cams_copy_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(cameras_copy_before_rescue);

    // Stage 2: PoSDKPreprocessor receives ONLY data_images (standard .posdk wiring — NO data_camera_models!)
    auto pre = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_preprocessor"));
    ASSERT_NE(pre, nullptr);
    pre->SetMethodOption("enable_cofem", "true");
    pre->SetMethodOption("cofem_video_bridge_rescue", "true");
    pre->SetMethodOption("cofem_video_bridge_min_inliers", "30");
    pre->SetMethodOption("cofem_video_bridge_max_frames_per_gap", "2");
    pre->SetMethodOption("cofem_video_thin_short_baseline", "false");
    pre->SetMethodOption("num_threads", "4");
    auto pre_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(pre->Build(images_data));
    ASSERT_NE(pre_out, nullptr);

    auto feats_data = pre_out->GetData("data_features");
    auto matches_data = pre_out->GetData("data_matches");
    auto feats_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::FeaturesInfo>(feats_data);
    auto matches_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::Matches>(matches_data);
    ASSERT_NE(feats_ptr, nullptr);
    ASSERT_NE(matches_ptr, nullptr);
    ASSERT_GT(feats_ptr->size(), 3u) << "Expected Stage-2 bridge rescue to append views >= 3";

    // Layer 1 check: video_extractor's original cameras_data must ALREADY resolve ALL rescued bridge views!
    for (std::size_t v = 0; v < feats_ptr->size(); ++v)
    {
        ASSERT_NE((*cams_ptr)[static_cast<PoSDK::types::ViewId>(v)], nullptr)
            << "Downstream video_extractor CameraModels returned nullptr for view " << v;
    }

    // Stage 3: Downstream TwoViewEstimator + Matches2Tracks + RotationAveraging
    if (!g_has_two_view_plugins)
    {
        GTEST_SKIP() << "two_view_estimator/poselib_model_estimator plugins not found; "
                        "Layer-1 companion CameraModels sync verified";
    }

    // 3A: Direct workflow wiring (video_extractor.data_camera_models -> two_view_estimator)
    {
        auto tv = CreateConfiguredTwoViewEstimator();
        ASSERT_NE(tv, nullptr);
        auto tv_in = std::make_shared<PoSDK::Interface::DataPackage>();
        tv_in->AddData("data_matches", matches_data);
        tv_in->AddData("data_features", feats_data);
        tv_in->AddData("data_camera_models", cameras_data);
        auto tv_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(tv->Build(tv_in));
        ASSERT_NE(tv_out, nullptr) << "TwoViewEstimator failed on rescued bridge views";
        auto rel_poses = PoSDK::Interface::GetDataPtr<PoSDK::types::RelativePoses>(
            tv_out->GetData("data_relative_poses"));
        ASSERT_NE(rel_poses, nullptr);
        ASSERT_FALSE(rel_poses->empty());

        bool has_bridge_pose = false;
        std::map<PoSDK::types::ViewId, std::vector<PoSDK::types::ViewId>> pose_adj;
        for (const auto &rp : *rel_poses)
        {
            const auto u = rp.GetViewIdI();
            const auto v = rp.GetViewIdJ();
            if (u >= 3u || v >= 3u) has_bridge_pose = true;
            pose_adj[u].push_back(v);
            pose_adj[v].push_back(u);
        }
        EXPECT_TRUE(has_bridge_pose) << "Expected TwoViewEstimator to estimate poses involving rescued bridge views";
        EXPECT_TRUE(CheckGraphConnected(pose_adj, 0u, 2u))
            << "Expected TwoViewEstimator relative pose graph to connect view 0..2 via rescued bridges";

        // Downstream Track Builder (method_matches2tracks)
        auto tb = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("method_matches2tracks"));
        ASSERT_NE(tb, nullptr);
        auto tb_in = std::make_shared<PoSDK::Interface::DataPackage>();
        tb_in->AddData("data_matches", tv_out->GetData("data_matches"));
        tb_in->AddData("data_features", feats_data);
        auto tb_out = tb->Build(tb_in);
        ASSERT_NE(tb_out, nullptr);
        auto tracks = PoSDK::Interface::GetDataPtr<PoSDK::types::Tracks>(
            std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(tb_out)
                ? std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(tb_out)->GetData("data_tracks")
                : tb_out);
        ASSERT_NE(tracks, nullptr);
        EXPECT_GT(tracks->size(), 50u);
    }

    // 3B: Out-of-process / CopyData JSON fallback inside TwoViewEstimator
    {
        EXPECT_EQ((*cams_copy_ptr)[3u], nullptr) << "Precondition: snapshot before rescue lacks bridge view 3";
        auto tv = CreateConfiguredTwoViewEstimator();
        ASSERT_NE(tv, nullptr);
        auto tv_in = std::make_shared<PoSDK::Interface::DataPackage>();
        tv_in->AddData("data_matches", matches_data);
        tv_in->AddData("data_features", feats_data);
        tv_in->AddData("data_camera_models", cameras_copy_before_rescue);
        auto tv_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(tv->Build(tv_in));
        ASSERT_NE(tv_out, nullptr) << "TwoViewEstimator JSON-fallback failed on copied CameraModels";
        for (std::size_t v = 0; v < feats_ptr->size(); ++v)
        {
            ASSERT_NE((*cams_copy_ptr)[static_cast<PoSDK::types::ViewId>(v)], nullptr)
                << "TwoViewEstimator JSON fallback left nullptr camera for view " << v;
        }
    }
}

TEST(MethodPoSDKVideoExtractorTest, RealMovEndToEndAllVsSmartKeyframeBenchmarkIfPresent)
{
    const fs::path mov_path = "/Users/caiqi/Downloads/IMG_3020.MOV";
    if (!fs::exists(mov_path))
        GTEST_SKIP() << "IMG_3020.MOV not present on this host";

    TempDirGuard tmp("posdk_real_mov_e2e_bench");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(mov_path.string(), "mov"));

    struct BenchResult
    {
        std::string mode;
        std::size_t extracted_frames = 0;
        std::size_t final_views = 0;
        std::size_t cofem_pairs = 0;
        std::size_t total_matches = 0;
        int rescued_bridges = 0;
        int thinned_vids = 0;
        std::size_t two_view_poses = 0;
        std::size_t tracks_count = 0;
        std::size_t null_cameras = 0;
        bool connected_start_to_end = false;
        double extract_s = 0.0;
        double cofem_s = 0.0;
        double two_view_s = 0.0;
    };

    auto run_mode = [&](const std::string &sampling_mode,
                        const std::string &preset,
                        const std::string &subdir) -> BenchResult {
        BenchResult r;
        r.mode = sampling_mode + (sampling_mode == "smart_keyframe" ? ("/" + preset) : "");

        const auto t0 = std::chrono::steady_clock::now();
        auto ve = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        EXPECT_NE(ve, nullptr);
        ve->SetMethodOption("sampling_mode", sampling_mode);
        ve->SetMethodOption("keyframe_preset", preset);
        ve->SetMethodOption("end_time_sec", "4.0");
        ve->SetMethodOption("max_image_edge", "960");
        ve->SetMethodOption("preserve_timed_exif", "true");
        ve->SetMethodOption("apply_display_transform", "true");
        ve->SetMethodOption("output_subdir", subdir);
        auto ve_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(ve->Build(vid_data));
        const auto t1 = std::chrono::steady_clock::now();
        r.extract_s = std::chrono::duration<double>(t1 - t0).count();
        EXPECT_NE(ve_out, nullptr);
        if (!ve_out) return r;

        auto images_data = ve_out->GetData("data_images");
        auto cameras_data = ve_out->GetData("data_camera_models");
        auto imgs_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(images_data);
        auto cams_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(cameras_data);
        r.extracted_frames = imgs_ptr ? imgs_ptr->size() : 0u;

        // Preprocessor receives ONLY data_images (standard workflow — data_camera_models bypasses it)
        const auto t2 = std::chrono::steady_clock::now();
        auto pre = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_preprocessor"));
        EXPECT_NE(pre, nullptr);
        pre->SetMethodOption("enable_cofem", "true");
        pre->SetMethodOption("num_threads", "8");
        auto pre_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(pre->Build(images_data));
        const auto t3 = std::chrono::steady_clock::now();
        r.cofem_s = std::chrono::duration<double>(t3 - t2).count();
        EXPECT_NE(pre_out, nullptr);
        if (!pre_out) return r;

        auto feats_data = pre_out->GetData("data_features");
        auto matches_data = pre_out->GetData("data_matches");
        auto feats_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::FeaturesInfo>(feats_data);
        auto matches_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::Matches>(matches_data);
        r.final_views = feats_ptr ? feats_ptr->size() : 0u;
        r.cofem_pairs = matches_ptr ? matches_ptr->size() : 0u;

        std::map<PoSDK::types::ViewId, std::vector<PoSDK::types::ViewId>> match_adj;
        std::set<PoSDK::types::ViewId> active_views;
        if (matches_ptr)
        {
            for (const auto &[vp, ms] : *matches_ptr)
            {
                r.total_matches += ms.size();
                if (ms.size() >= 20u)
                {
                    match_adj[vp.first].push_back(vp.second);
                    match_adj[vp.second].push_back(vp.first);
                    active_views.insert(vp.first);
                    active_views.insert(vp.second);
                }
            }
        }
        if (!active_views.empty())
        {
            r.connected_start_to_end =
                CheckGraphConnected(match_adj, *active_views.begin(), *active_views.rbegin());
        }

        // Check ZERO null camera pointers on video_extractor's original data_camera_models
        for (std::size_t v = 0; v < r.final_views; ++v)
        {
            if (!cams_ptr || !(*cams_ptr)[static_cast<PoSDK::types::ViewId>(v)])
                ++r.null_cameras;
        }

        const std::string cl_json = ReadText(tmp.path / subdir / "cofem_video_closed_loop.json");
        if (!cl_json.empty())
        {
            r.rescued_bridges = CountJsonKeyOccurrences(cl_json, "\"bridge_vid\"");
            r.thinned_vids = CountJsonIntArrayItems(cl_json, "thinned_vids");
        }

        if (g_has_two_view_plugins && matches_data && feats_data && cameras_data)
        {
            const auto t4 = std::chrono::steady_clock::now();
            auto tv = CreateConfiguredTwoViewEstimator();
            if (tv)
            {
                auto tv_in = std::make_shared<PoSDK::Interface::DataPackage>();
                tv_in->AddData("data_matches", matches_data);
                tv_in->AddData("data_features", feats_data);
                tv_in->AddData("data_camera_models", cameras_data);
                auto tv_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(tv->Build(tv_in));
                const auto t5 = std::chrono::steady_clock::now();
                r.two_view_s = std::chrono::duration<double>(t5 - t4).count();
                EXPECT_NE(tv_out, nullptr);
                if (tv_out)
                {
                    auto rp = PoSDK::Interface::GetDataPtr<PoSDK::types::RelativePoses>(
                        tv_out->GetData("data_relative_poses"));
                    if (rp)
                    {
                        r.two_view_poses = rp->size();
                        std::map<PoSDK::types::ViewId, std::vector<PoSDK::types::ViewId>> pose_adj;
                        std::set<PoSDK::types::ViewId> pose_views;
                        for (const auto &p : *rp)
                        {
                            pose_adj[p.GetViewIdI()].push_back(p.GetViewIdJ());
                            pose_adj[p.GetViewIdJ()].push_back(p.GetViewIdI());
                            pose_views.insert(p.GetViewIdI());
                            pose_views.insert(p.GetViewIdJ());
                        }
                        if (!pose_views.empty())
                        {
                            r.connected_start_to_end = r.connected_start_to_end &&
                                CheckGraphConnected(pose_adj, *pose_views.begin(), *pose_views.rbegin());
                        }
                    }

                    auto tb = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
                        PoSDK::FactoryMethod::Create("method_matches2tracks"));
                    if (tb)
                    {
                        auto tb_in = std::make_shared<PoSDK::Interface::DataPackage>();
                        tb_in->AddData("data_matches", tv_out->GetData("data_matches"));
                        tb_in->AddData("data_features", feats_data);
                        auto tb_out = tb->Build(tb_in);
                        if (tb_out)
                        {
                            auto pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(tb_out);
                            auto tr = PoSDK::Interface::GetDataPtr<PoSDK::types::Tracks>(
                                pkg ? pkg->GetData("data_tracks") : tb_out);
                            if (tr) r.tracks_count = tr->size();
                        }
                    }
                }
            }
        }
        return r;
    };

    const BenchResult b_all = run_mode("all", "balanced", "bench_all");
    const BenchResult b_kf = run_mode("smart_keyframe", "balanced", "bench_smart_kf");

    std::cout << std::fixed << std::setprecision(3)
              << "\n=== [IMG_3020.MOV 4s @960px End-to-End Benchmark] ===\n"
              << "mode=" << b_all.mode
              << " extracted=" << b_all.extracted_frames
              << " final_views=" << b_all.final_views
              << " extract_s=" << b_all.extract_s
              << " cofem_pairs=" << b_all.cofem_pairs
              << " cofem_s=" << b_all.cofem_s
              << " rescued=" << b_all.rescued_bridges
              << " thinned=" << b_all.thinned_vids
              << " two_view_poses=" << b_all.two_view_poses
              << " two_view_s=" << b_all.two_view_s
              << " tracks=" << b_all.tracks_count
              << " null_cams=" << b_all.null_cameras
              << " connected=" << b_all.connected_start_to_end << "\n"
              << "mode=" << b_kf.mode
              << " extracted=" << b_kf.extracted_frames
              << " final_views=" << b_kf.final_views
              << " extract_s=" << b_kf.extract_s
              << " cofem_pairs=" << b_kf.cofem_pairs
              << " cofem_s=" << b_kf.cofem_s
              << " rescued=" << b_kf.rescued_bridges
              << " thinned=" << b_kf.thinned_vids
              << " two_view_poses=" << b_kf.two_view_poses
              << " two_view_s=" << b_kf.two_view_s
              << " tracks=" << b_kf.tracks_count
              << " null_cams=" << b_kf.null_cameras
              << " connected=" << b_kf.connected_start_to_end << "\n";

    EXPECT_EQ(b_all.null_cameras, 0u);
    EXPECT_EQ(b_kf.null_cameras, 0u);
    EXPECT_TRUE(b_all.connected_start_to_end);
    EXPECT_TRUE(b_kf.connected_start_to_end);
    EXPECT_LT(b_kf.extracted_frames, b_all.extracted_frames / 3u);
    EXPECT_LT(b_kf.cofem_pairs, b_all.cofem_pairs / 4u);
    EXPECT_LT(b_kf.cofem_s, b_all.cofem_s);
    if (g_has_two_view_plugins)
    {
        EXPECT_GT(b_all.two_view_poses, 0u);
        EXPECT_GT(b_kf.two_view_poses, 0u);
        EXPECT_GT(b_kf.tracks_count, 50u);
    }
}

TEST(MethodPoSDKVideoExtractorTest, FullBlindVideoSfMAndDownstreamStaleCameraFallbackIfPresent)
{
    const fs::path mov_path = "/Users/caiqi/Downloads/IMG_3020.MOV";
    if (!fs::exists(mov_path))
        GTEST_SKIP() << "IMG_3020.MOV not present on this host";
    if (!g_has_full_sfm_plugins)
        GTEST_SKIP() << "Full SfM plugin set (RA/Fresh2/HAR) not present in build tree";

    TempDirGuard tmp("posdk_full_blind_sfm_stale_cam");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(mov_path.string(), "mov"));

    // 1. Video Extractor (smart_keyframe/balanced, 4s @ 960px -> triggers Stage-2 bridge rescue)
    auto ve = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_video_extractor"));
    ASSERT_NE(ve, nullptr);
    ve->SetMethodOption("sampling_mode", "smart_keyframe");
    ve->SetMethodOption("keyframe_preset", "balanced");
    ve->SetMethodOption("end_time_sec", "4.0");
    ve->SetMethodOption("max_image_edge", "960");
    ve->SetMethodOption("preserve_timed_exif", "true");
    ve->SetMethodOption("apply_display_transform", "true");
    ve->SetMethodOption("output_subdir", "blind_sfm_frames");
    auto ve_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(ve->Build(vid_data));
    ASSERT_NE(ve_out, nullptr);

    auto images_data = ve_out->GetData("data_images");
    auto cameras_data = ve_out->GetData("data_camera_models");
    auto imgs_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(images_data);
    auto cams_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(cameras_data);
    ASSERT_NE(imgs_ptr, nullptr);
    ASSERT_NE(cams_ptr, nullptr);
    const std::size_t n_extracted = imgs_ptr->size();

    // Capture three independent stale CameraModels snapshots BEFORE PoSDKPreprocessor runs
    // (simulating out-of-process cameras.pb reloads bypassing both Layer-1 and TwoViewEstimator)
    auto stale_cams_pe = cameras_data->CopyData();
    auto stale_cams_fresh = cameras_data->CopyData();
    auto stale_cams_har = cameras_data->CopyData();

    // 2. PoSDKPreprocessor (receives ONLY data_images, mirroring pomvg-video-calib-blind.posdk)
    auto pre = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_preprocessor"));
    ASSERT_NE(pre, nullptr);
    pre->SetMethodOption("enable_cofem", "true");
    pre->SetMethodOption("num_threads", "8");
    auto pre_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(pre->Build(images_data));
    ASSERT_NE(pre_out, nullptr);

    auto feats_data = pre_out->GetData("data_features");
    auto matches_data = pre_out->GetData("data_matches");
    auto feats_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::FeaturesInfo>(feats_data);
    ASSERT_NE(feats_ptr, nullptr);
    ASSERT_GT(feats_ptr->size(), n_extracted)
        << "Expected Stage-2 bridge rescue on IMG_3020.MOV smart_keyframe/balanced";
    const std::size_t n_final = feats_ptr->size();

    // Precondition: stale copies lack bridge views, live companion has all views
    auto stale_pe_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(stale_cams_pe);
    auto stale_fresh_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(stale_cams_fresh);
    auto stale_har_ptr = PoSDK::Interface::GetDataPtr<PoSDK::types::CameraModels>(stale_cams_har);
    EXPECT_EQ((*stale_pe_ptr)[static_cast<PoSDK::types::ViewId>(n_extracted)], nullptr);
    for (std::size_t v = 0; v < n_final; ++v)
        EXPECT_NE((*cams_ptr)[static_cast<PoSDK::types::ViewId>(v)], nullptr);

    // 3. TwoViewEstimator
    auto tv = CreateConfiguredTwoViewEstimator();
    ASSERT_NE(tv, nullptr);
    tv->SetMethodOption("enable_rotation_graph_filter", "true");
    tv->SetMethodOption("rotation_graph_filter_mode", "local_cycle");
    tv->SetMethodOption("rotation_graph_preserve_connectivity", "true");
    tv->SetMethodOption("rotation_graph_sync_match_inliers", "true");
    tv->SetMethodOption("output_rotation_hypothesis_reservoir", "true");
    auto tv_in = std::make_shared<PoSDK::Interface::DataPackage>();
    tv_in->AddData("data_matches", matches_data);
    tv_in->AddData("data_features", feats_data);
    tv_in->AddData("data_camera_models", cameras_data);
    auto tv_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(tv->Build(tv_in));
    ASSERT_NE(tv_out, nullptr);
    auto rp_data = tv_out->GetData("data_relative_poses");
    auto rr_data = tv_out->GetData("data_relative_rotations");
    auto tv_matches_data = tv_out->GetData("data_matches");

    // 4. Rotation Averaging
    auto ra = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("method_rotation_averaging"));
    ASSERT_NE(ra, nullptr);
    ra->SetMethodOption("rotation_estimator", "Chatterjee");
    auto ra_raw = ra->Build(rp_data);
    ASSERT_NE(ra_raw, nullptr);
    auto ra_pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(ra_raw);
    auto gp_ra_data = ra_pkg ? ra_pkg->GetData("data_global_poses") : ra_raw;
    ASSERT_NE(gp_ra_data, nullptr);

    // 5. Track Builder (raw_candidates mode matching pomvg-video-calib-blind.posdk)
    auto tb = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("method_matches2tracks"));
    ASSERT_NE(tb, nullptr);
    tb->SetMethodOption("match_selection_mode", "all_matches");
    tb->SetMethodOption("track_building_mode", "raw_candidates");
    tb->SetMethodOption("enforce_max_track_length", "false");
    tb->SetPriorInfo(tv_matches_data, "data_matches");
    auto tb_in = std::make_shared<PoSDK::Interface::DataPackage>();
    tb_in->AddData("data_matches", matches_data);
    tb_in->AddData("data_features", feats_data);
    auto tb_raw = tb->Build(tb_in);
    ASSERT_NE(tb_raw, nullptr);
    auto tb_pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(tb_raw);
    auto tracks_data = tb_pkg ? tb_pkg->GetData("data_tracks") : tb_raw;
    ASSERT_NE(tracks_data, nullptr);

    // 6. PoseEngine Combined (blind fixed_intrinsics=false) using STALE copied CameraModels!
    //    Must self-repair missing bridge views via Layer-2 JSON fallback and succeed!
    auto pe = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
        PoSDK::FactoryMethod::Create("posdk_pose_engine"));
    ASSERT_NE(pe, nullptr);
    pe->SetMethodOption("mode", "combined");
    pe->SetMethodOption("fixed_intrinsics", "false");
    pe->SetMethodOption("intrinsic_grouping_mode", "auto");
    pe->SetMethodOption("pa_backend_solver", "pure_pose_pa_lie");
    pe->SetMethodOption("num_threads", "8");
    pe->SetPriorInfo(rr_data, "data_relative_rotations");
    pe->SetPriorInfo(rp_data, "data_relative_poses");
    pe->SetPriorInfo(matches_data, "data_matches");
    pe->SetPriorInfo(feats_data, "data_features");
    auto pe_in = std::make_shared<PoSDK::Interface::DataPackage>();
    pe_in->AddData("data_global_poses", gp_ra_data);
    pe_in->AddData("data_tracks", tracks_data);
    pe_in->AddData("data_camera_models", stale_cams_pe);
    auto pe_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(pe->Build(pe_in));
    ASSERT_NE(pe_out, nullptr) << "PoSDKPoseEngine failed on stale copied CameraModels";
    for (std::size_t v = 0; v < n_final; ++v)
    {
        EXPECT_NE((*stale_pe_ptr)[static_cast<PoSDK::types::ViewId>(v)], nullptr)
            << "PoSDKPoseEngine left nullptr camera for view " << v;
    }

    auto gp_pe_data = pe_out->GetData("data_global_poses");
    auto tr_pe_data = pe_out->GetData("data_tracks");
    auto pgq_data = pe_out->GetData("data_pose_graph_quality");
    ASSERT_NE(gp_pe_data, nullptr);
    ASSERT_NE(tr_pe_data, nullptr);

    // 7. RobustTrackEstablishment (fresh2) with STALE copied CameraModels
    {
        EXPECT_EQ((*stale_fresh_ptr)[static_cast<PoSDK::types::ViewId>(n_extracted)], nullptr);
        auto fresh = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("robust_track_establishment"));
        ASSERT_NE(fresh, nullptr);
        const fs::path fresh_ini =
            "/Users/caiqi/Documents/PoMVG/PoSDK_github/plugins/methods/MethodRobustTrackEstablishment/robust_track_establishment.ini";
        if (fs::exists(fresh_ini))
            fresh->LoadMethodOptions(fresh_ini.string(), "robust_track_establishment");
        fresh->SetMethodOption("rebuild_structure", "true");
        fresh->SetMethodOption("rebuild_commit_policy", "fresh_rebuild");
        fresh->SetMethodOption("num_threads", "8");
        if (pgq_data) fresh->SetPriorInfo(pgq_data, "data_pose_graph_quality");
        auto f_in = std::make_shared<PoSDK::Interface::DataPackage>();
        f_in->AddData("data_tracks", tr_pe_data);
        f_in->AddData("data_global_poses", gp_pe_data);
        f_in->AddData("data_camera_models", stale_cams_fresh);
        f_in->AddData("data_features", feats_data);
        f_in->AddData("data_matches", matches_data);
        auto f_out = fresh->Build(f_in);
        EXPECT_NE(f_out, nullptr) << "RobustTrackEstablishment failed on stale copied CameraModels";
        for (std::size_t v = 0; v < n_final; ++v)
        {
            EXPECT_NE((*stale_fresh_ptr)[static_cast<PoSDK::types::ViewId>(v)], nullptr)
                << "RobustTrackEstablishment left nullptr camera for view " << v;
        }
    }

    // 8. HierarchicalAnalyticalReconstruction (HAR) with STALE copied CameraModels
    {
        EXPECT_EQ((*stale_har_ptr)[static_cast<PoSDK::types::ViewId>(n_extracted)], nullptr);
        auto har = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("hierarchical_analytical_reconstruction"));
        ASSERT_NE(har, nullptr);
        const fs::path har_ini =
            "/Users/caiqi/Documents/PoMVG/PoSDK_github/plugins/methods/MethodHierarchicalAnalyticalReconstruction/hierarchical_analytical_reconstruction.ini";
        if (fs::exists(har_ini))
            har->LoadMethodOptions(har_ini.string(), "hierarchical_analytical_reconstruction");
        har->SetMethodOption("cluster_depth_maximum_reprojection_error_px", "1.0");
        har->SetMethodOption("cluster_depth_strong_freeze_maximum_reprojection_error_px", "1.0");
        har->SetMethodOption("cluster_depth_ray_tube_maximum_radius_px", "40.0");
        har->SetMethodOption("num_threads", "8");
        if (pgq_data) har->SetPriorInfo(pgq_data, "data_pose_graph_quality");
        auto har_in = std::make_shared<PoSDK::Interface::DataPackage>();
        har_in->AddData("data_tracks", tr_pe_data);
        har_in->AddData("data_global_poses", gp_pe_data);
        har_in->AddData("data_camera_models", stale_cams_har);
        har_in->AddData("data_features", feats_data);
        auto har_out = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(har->Build(har_in));
        ASSERT_NE(har_out, nullptr) << "HAR failed on stale copied CameraModels";
        for (std::size_t v = 0; v < n_final; ++v)
        {
            EXPECT_NE((*stale_har_ptr)[static_cast<PoSDK::types::ViewId>(v)], nullptr)
                << "HAR left nullptr camera for view " << v;
        }
        auto pts = PoSDK::Interface::GetDataPtr<PoSDK::types::WorldPointInfo>(
            har_out->GetData("data_points_3d"));
        ASSERT_NE(pts, nullptr);
        EXPECT_GT(pts->size(), 50u) << "Expected HAR to reconstruct >50 3D points on IMG_3020.MOV";
        std::cout << "[FullBlindVideoSfM IMG_3020.MOV] extracted=" << n_extracted
                  << " final_views=" << n_final
                  << " har_3d_points=" << pts->size() << std::endl;
    }
}

namespace
{
    double ComputePSNRBGRA(const std::vector<unsigned char> &a,
                           const std::vector<unsigned char> &b)
    {
        if (a.size() != b.size() || a.empty())
            return 0.0;
        double mse = 0.0;
        std::size_t count = 0;
        for (std::size_t i = 0; i < a.size(); i += 4)
        {
            for (int c = 0; c < 3; ++c)
            {
                const double d = static_cast<double>(a[i + c]) - static_cast<double>(b[i + c]);
                mse += d * d;
                ++count;
            }
        }
        mse /= static_cast<double>(std::max<std::size_t>(1, count));
        if (mse <= 1e-12)
            return 99.0;
        return 10.0 * std::log10((255.0 * 255.0) / mse);
    }

    void BuildReferenceNV12ToUprightBGRA(const unsigned char *y_plane,
                                         const unsigned char *uv_plane,
                                         int raw_w,
                                         int raw_h,
                                         int rotation_cw_deg,
                                         bool is_full_range,
                                         bool is_bt601,
                                         std::vector<unsigned char> &out,
                                         int &out_w,
                                         int &out_h)
    {
        const int uv_w = (raw_w + 1) / 2;
        cv::Mat raw_bgra(raw_h, raw_w, CV_8UC4);
        const double y_off = is_full_range ? 0.0 : 16.0;
        const double c_y = is_full_range ? 1.0 : (255.0 / 219.0);
        const double c_uv = is_full_range ? 1.0 : (255.0 / 224.0);
        const double r_cr = (is_bt601 ? 1.402000 : 1.574800) * c_uv;
        const double g_cb = (is_bt601 ? -0.344136 : -0.187324) * c_uv;
        const double g_cr = (is_bt601 ? -0.714136 : -0.468124) * c_uv;
        const double b_cb = (is_bt601 ? 1.772000 : 1.855600) * c_uv;
        for (int y = 0; y < raw_h; ++y)
        {
            for (int x = 0; x < raw_w; ++x)
            {
                const double Y = (static_cast<double>(y_plane[y * raw_w + x]) - y_off) * c_y;
                const int ux = x >> 1;
                const int uy = y >> 1;
                const double cb = static_cast<double>(uv_plane[(uy * uv_w + ux) * 2 + 0]) - 128.0;
                const double cr = static_cast<double>(uv_plane[(uy * uv_w + ux) * 2 + 1]) - 128.0;
                unsigned char *px = raw_bgra.ptr<unsigned char>(y) + x * 4;
                px[0] = static_cast<unsigned char>(std::clamp(std::llround(Y + b_cb * cb), 0LL, 255LL));
                px[1] = static_cast<unsigned char>(std::clamp(std::llround(Y + g_cb * cb + g_cr * cr), 0LL, 255LL));
                px[2] = static_cast<unsigned char>(std::clamp(std::llround(Y + r_cr * cr), 0LL, 255LL));
                px[3] = 255;
            }
        }
        cv::Mat rot;
        if (rotation_cw_deg == 90) cv::rotate(raw_bgra, rot, cv::ROTATE_90_CLOCKWISE);
        else if (rotation_cw_deg == 180) cv::rotate(raw_bgra, rot, cv::ROTATE_180);
        else if (rotation_cw_deg == 270) cv::rotate(raw_bgra, rot, cv::ROTATE_90_COUNTERCLOCKWISE);
        else rot = raw_bgra;
        if (!rot.isContinuous()) rot = rot.clone();
        out_w = rot.cols;
        out_h = rot.rows;
        out.assign(rot.data, rot.data + static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4U);
    }
} // namespace

TEST(MethodPoSDKVideoExtractorTest, NV12ToUprightBGRAMatchesReferenceAndRotations)
{
    using namespace PoSDK::video_extractor;
    const std::vector<std::pair<int, int>> dims = {{64, 48}, {67, 49}};
    const std::vector<int> rots = {0, 90, 180, 270};
    for (const auto &[w, h] : dims)
    {
        const int uv_w = (w + 1) / 2;
        const int uv_h = (h + 1) / 2;
        std::vector<unsigned char> y_plane(static_cast<std::size_t>(w) * h);
        std::vector<unsigned char> uv_plane(static_cast<std::size_t>(uv_w) * uv_h * 2U);
        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
                y_plane[y * w + x] = static_cast<unsigned char>(24 + ((x * 3 + y * 5) % 190));
        }
        for (int uy = 0; uy < uv_h; ++uy)
        {
            for (int ux = 0; ux < uv_w; ++ux)
            {
                // Distinct quadrants: pure-ish blue, red, green, neutral to catch R/B swaps
                unsigned char cb = 128, cr = 128;
                if (uy < uv_h / 2 && ux < uv_w / 2) { cb = 210; cr = 80; }       // blue-ish
                else if (uy < uv_h / 2 && ux >= uv_w / 2) { cb = 90; cr = 220; } // red-ish
                else if (uy >= uv_h / 2 && ux < uv_w / 2) { cb = 85; cr = 75; }  // green-ish
                uv_plane[(uy * uv_w + ux) * 2 + 0] = cb;
                uv_plane[(uy * uv_w + ux) * 2 + 1] = cr;
            }
        }
        for (bool is_full_range : {false, true})
        {
            for (bool is_bt601 : {false, true})
            {
                for (int rot : rots)
                {
                    std::vector<unsigned char> ref_bgra, cv_bgra, mat_bgra;
                    int rw = 0, rh = 0, cw = 0, ch = 0, mw = 0, mh = 0;
                    BuildReferenceNV12ToUprightBGRA(
                        y_plane.data(), uv_plane.data(), w, h, rot, is_full_range, is_bt601,
                        ref_bgra, rw, rh);
                    ASSERT_TRUE(ConvertNV12ToUprightBGRA(
                        y_plane.data(), w, uv_plane.data(), uv_w * 2, w, h, rot, is_full_range, is_bt601,
                        cv_bgra, cw, ch));
                    EXPECT_EQ(cw, rw);
                    EXPECT_EQ(ch, rh);
                    const double psnr_cv = ComputePSNRBGRA(ref_bgra, cv_bgra);
                    EXPECT_GT(psnr_cv, 45.0)
                        << "OpenCV NV12 mismatch w=" << w << " h=" << h
                        << " rot=" << rot << " full=" << is_full_range << " bt601=" << is_bt601;

                    RawFrameBuffer raw;
                    raw.format = RawPixelFormat::NV12;
                    raw.raw_w = w;
                    raw.raw_h = h;
                    raw.rotation_cw_deg = rot;
                    raw.is_full_range = is_full_range;
                    raw.is_bt601 = is_bt601;
                    raw.data.reserve(y_plane.size() + uv_plane.size());
                    raw.data.insert(raw.data.end(), y_plane.begin(), y_plane.end());
                    raw.data.insert(raw.data.end(), uv_plane.begin(), uv_plane.end());
                    ASSERT_TRUE(MaterializeRawFrameToUprightBGRA(raw, 0, mat_bgra, mw, mh));
                    EXPECT_EQ(mw, rw);
                    EXPECT_EQ(mh, rh);
                    const double psnr_mat = ComputePSNRBGRA(ref_bgra, mat_bgra);
                    EXPECT_GT(psnr_mat, 45.0)
                        << "Materialize(vImage) NV12 mismatch w=" << w << " h=" << h
                        << " rot=" << rot << " full=" << is_full_range << " bt601=" << is_bt601;
                }
            }
        }
    }
}

TEST(MethodPoSDKVideoExtractorTest, ParallelEncodeDeterministicOutput)
{
    TempDirGuard tmp("posdk_parallel_encode_det");
    PoSDK::OutputDirectoryManager::SetOutputBaseDirectory(tmp.path.string());

    fs::path vid_path = tmp.path / "synth_det.mp4";
    ASSERT_TRUE(CreateSyntheticVideo(vid_path, 36, 320, 240, 30.0, true));

    auto vid_data = PoSDK::FactoryData::Create("data_video");
    ASSERT_TRUE(vid_data->Load(vid_path.string(), vid_path.extension().string()));

    for (const char *backend : {"avfoundation", "opencv"})
    {
        if (std::string(backend) == "opencv")
            setenv("POSDK_VIDEO_EXTRACTOR_BACKEND", "opencv", 1);
        else
            unsetenv("POSDK_VIDEO_EXTRACTOR_BACKEND");

        auto ve = std::dynamic_pointer_cast<PoSDK::Interface::MethodPreset>(
            PoSDK::FactoryMethod::Create("posdk_video_extractor"));
        ASSERT_NE(ve, nullptr);
        ve->SetMethodOption("sampling_mode", "all");
        ve->SetMethodOption("frame_stride", "1");
        ve->SetMethodOption("image_format", "jpg");
        ve->SetMethodOption("output_subdir", std::string("out_") + backend);
        auto out_pkg = std::dynamic_pointer_cast<PoSDK::Interface::DataPackage>(ve->Build(vid_data));
        ASSERT_NE(out_pkg, nullptr) << "backend=" << backend;

        auto imgs = PoSDK::Interface::GetDataPtr<PoSDK::types::ImagePaths>(out_pkg->GetData("data_images"));
        ASSERT_NE(imgs, nullptr);
        ASSERT_GE(imgs->size(), 30u) << "backend=" << backend;

        const fs::path fmap_path = tmp.path / (std::string("out_") + backend) / "frame_map.json";
        ASSERT_TRUE(fs::exists(fmap_path));
        const std::string fmap = ReadText(fmap_path);
        for (std::size_t i = 0; i < imgs->size(); ++i)
        {
            char fname[64];
            std::snprintf(fname, sizeof(fname), "frame_%06zu.jpg", i);
            const fs::path fp = tmp.path / (std::string("out_") + backend) / fname;
            ASSERT_TRUE(fs::exists(fp)) << "Missing " << fp.string();
            const cv::Mat decoded = cv::imread(fp.string(), cv::IMREAD_COLOR);
            ASSERT_FALSE(decoded.empty());
            EXPECT_EQ(decoded.cols, 320);
            EXPECT_EQ(decoded.rows, 240);
            const std::string needle = std::string("\"vid\": ") + std::to_string(i) + ",";
            EXPECT_NE(fmap.find(needle), std::string::npos) << "Missing vid " << i;
        }
    }
    unsetenv("POSDK_VIDEO_EXTRACTOR_BACKEND");
}

TEST(MethodPoSDKVideoExtractorTest, SmartKeyframeSelectorPyramidAndGatingParity)
{
    using namespace PoSDK::video_extractor;

    // 1. Verify CV_16S Laplacian variance matches CV_64F reference (<1e-3 relative error)
    const int lw = 192, lh = 144;
    std::mt19937 rng(42);
    std::uniform_int_distribution<int> dist(0, 255);
    cv::Mat gray_ref(lh, lw, CV_8UC1);
    std::vector<unsigned char> bgra(static_cast<std::size_t>(lw) * lh * 4U);
    for (int y = 0; y < lh; ++y)
    {
        for (int x = 0; x < lw; ++x)
        {
            const unsigned char v = static_cast<unsigned char>(dist(rng));
            bgra[(y * lw + x) * 4 + 0] = v;
            bgra[(y * lw + x) * 4 + 1] = v;
            bgra[(y * lw + x) * 4 + 2] = v;
            bgra[(y * lw + x) * 4 + 3] = 255;
            gray_ref.at<unsigned char>(y, x) = v;
        }
    }
    cv::Mat bgra_mat(lh, lw, CV_8UC4, bgra.data());
    cv::Mat gray_cv;
    cv::cvtColor(bgra_mat, gray_cv, cv::COLOR_BGRA2GRAY);
    cv::Mat lap64;
    cv::Laplacian(gray_cv, lap64, CV_64F);
    cv::Scalar mean64, std64;
    cv::meanStdDev(lap64, mean64, std64);
    const double var64 = std64[0] * std64[0];
    const double var16 = ComputeLaplacianVarianceBGRA(bgra.data(), lw, lh, lw * 4);
    ASSERT_GT(var64, 1.0);
    EXPECT_LT(std::abs(var16 - var64) / var64, 1e-3);

    // 2. Verify PushFrameWithGray + lazy capture_raw matches legacy PushFrame exactly
    VideoExtractOptions opt;
    opt.sampling_mode = "smart_keyframe";
    opt.keyframe_preset = "balanced";

    SmartKeyframeSelector sel_legacy(opt);
    SmartKeyframeSelector sel_lazy(opt);
    std::vector<SmartEmittedFrame> out_legacy, out_lazy;

    // Build a textured canvas with rich corners, shift horizontally across 30 frames
    const int cw = 480, ch = 360;
    cv::Mat canvas(ch, cw + 200, CV_8UC4, cv::Scalar(30, 30, 30, 255));
    for (int i = 0; i < 60; ++i)
    {
        const int x = 20 + (i * 47) % (cw + 160);
        const int y = 20 + (i * 73) % (ch - 40);
        cv::rectangle(canvas, cv::Rect(x, y, 22, 22),
                      cv::Scalar(50 + (i * 31) % 200, 80 + (i * 19) % 170, 120 + (i * 13) % 130, 255),
                      cv::FILLED);
    }

    int capture_calls = 0;
    for (int f = 0; f < 30; ++f)
    {
        const int ox = std::min(190, f * 6);
        cv::Mat crop = canvas(cv::Rect(ox, 0, cw, ch)).clone();
        std::vector<unsigned char> frame_bgra(
            crop.data, crop.data + static_cast<std::size_t>(cw) * ch * 4U);

        SmartCandidateFrame sc;
        sc.raw_idx = f;
        sc.t_s = static_cast<double>(f) / 30.0;
        sc.width = cw;
        sc.height = ch;
        sc.bgra = frame_bgra;
        sel_legacy.PushFrame(std::move(sc), out_legacy);

        cv::Mat gray;
        cv::cvtColor(crop, gray, cv::COLOR_BGRA2GRAY);
        SmartCandidateInfo info;
        info.raw_idx = f;
        info.t_s = static_cast<double>(f) / 30.0;
        info.width = cw;
        info.height = ch;
        info.scale_to_output = 1.0;
        auto cb = [&]() -> RawFrameBuffer {
            ++capture_calls;
            RawFrameBuffer rb;
            rb.format = RawPixelFormat::BGRA;
            rb.raw_w = cw;
            rb.raw_h = ch;
            rb.data = frame_bgra;
            return rb;
        };
        sel_lazy.PushFrameWithGray(
            info, gray.data, gray.cols, gray.rows, static_cast<int>(gray.step), cb, out_lazy);
    }
    sel_legacy.Finish(out_legacy);
    sel_lazy.Finish(out_lazy);

    ASSERT_GT(capture_calls, 0);
    ASSERT_EQ(out_lazy.size(), out_legacy.size());
    for (std::size_t i = 0; i < out_legacy.size(); ++i)
    {
        EXPECT_EQ(out_lazy[i].raw_idx, out_legacy[i].raw_idx);
        EXPECT_EQ(out_lazy[i].motion_type, out_legacy[i].motion_type);
        EXPECT_TRUE(out_lazy[i].has_raw_frame);
    }
    // Invalid empty gray must never invoke capture_raw
    const int before_empty = capture_calls;
    SmartCandidateInfo empty_info;
    empty_info.raw_idx = 999;
    empty_info.width = cw;
    empty_info.height = ch;
    std::vector<SmartEmittedFrame> dummy;
    sel_lazy.PushFrameWithGray(empty_info, nullptr, 0, 0, 0, [&]() -> RawFrameBuffer {
        ++capture_calls;
        return {};
    }, dummy);
    EXPECT_EQ(capture_calls, before_empty);
}

TEST(MethodPoSDKVideoExtractorTest, HighFpsCruiseStrideSwitchesBackToFullRateInWindow)
{
    using namespace PoSDK::video_extractor;

    VideoExtractOptions opt;
    opt.sampling_mode = "smart_keyframe";
    opt.keyframe_preset = "balanced";
    opt.kf_sharpness_window = 5;
    SmartKeyframeSelector sel(opt);

    // Before first anchor, must prefer full rate
    EXPECT_TRUE(sel.ShouldPreferFullRate());

    const int cw = 480, ch = 360;
    cv::Mat canvas(ch, cw + 240, CV_8UC1, cv::Scalar(25));
    for (int i = 0; i < 70; ++i)
    {
        const int x = 15 + (i * 53) % (cw + 200);
        const int y = 15 + (i * 71) % (ch - 30);
        cv::rectangle(canvas, cv::Rect(x, y, 20, 20), cv::Scalar(110 + (i * 23) % 140), cv::FILLED);
    }

    auto make_cb = [&](const cv::Mat &g) {
        return [g]() -> RawFrameBuffer {
            RawFrameBuffer rb;
            rb.format = RawPixelFormat::NV12;
            rb.raw_w = g.cols;
            rb.raw_h = g.rows;
            const std::size_t yb = static_cast<std::size_t>(g.cols) * g.rows;
            const std::size_t uvb = static_cast<std::size_t>((g.cols + 1) / 2) * ((g.rows + 1) / 2) * 2U;
            rb.data.resize(yb + uvb, 128);
            std::memcpy(rb.data.data(), g.data, yb);
            return rb;
        };
    };

    std::vector<SmartEmittedFrame> emitted;
    bool saw_cruise_allowed = false;
    bool saw_full_rate_during_motion = false;
    for (int f = 0; f < 40; ++f)
    {
        // Frames 0..10: static cruise; frames 11..39: brisk motion triggering window
        const int ox = (f <= 10) ? 0 : std::min(220, (f - 10) * 8);
        cv::Mat g = canvas(cv::Rect(ox, 0, cw, ch)).clone();
        SmartCandidateInfo info;
        info.raw_idx = f;
        info.t_s = static_cast<double>(f) / 60.0;
        info.width = cw;
        info.height = ch;
        info.scale_to_output = 1.0;
        sel.PushFrameWithGray(info, g.data, cw, ch, cw, make_cb(g), emitted);
        if (f >= 2 && f <= 10 && !sel.ShouldPreferFullRate())
            saw_cruise_allowed = true;
        if (f > 10 && sel.ShouldPreferFullRate())
            saw_full_rate_during_motion = true;
    }
    sel.Finish(emitted);
    EXPECT_TRUE(saw_cruise_allowed);
    EXPECT_TRUE(saw_full_rate_during_motion);
    EXPECT_GE(emitted.size(), 2u);
}
