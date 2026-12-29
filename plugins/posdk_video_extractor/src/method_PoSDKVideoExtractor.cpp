/**
 * @file method_PoSDKVideoExtractor.cpp
 * @brief Built-in PoSDK Video Frame Extractor method implementation | 内置 PoSDK 视频拆帧方法实现
 * @copyright Copyright (c) 2026 Qi Cai
 */

#include "method_PoSDKVideoExtractor.hpp"
#include "smart_keyframe_selector.hpp"
#ifdef __APPLE__
#include "avfoundation_video_extractor.hpp"
#include <dlfcn.h>
#endif

#include <po_core.hpp>
#include <po_core/posdk_register.hpp>
#include <po_core/po_logger.hpp>
#include <po_core/ProfilerManager.hpp>
#include <po_core/output_directory_manager.hpp>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace PoSDKPlugin
{
    using namespace PoSDK;
    using namespace PoSDK::Interface;
    using namespace PoSDK::types;
    namespace
    {
        std::string LowerAscii(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            return s;
        }

        std::string JsonEscape(const std::string &s)
        {
            std::string out;
            out.reserve(s.size() + 8);
            for (unsigned char c : s)
            {
                switch (c)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20)
                    {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    }
                    else
                    {
                        out.push_back(static_cast<char>(c));
                    }
                }
            }
            return out;
        }

        struct OpenCvPending
        {
            bool has_data = false;
            long long win_idx = -1;
            int raw_idx = 0;
            double t_s = 0.0;
            double sharpness = 0.0;
            double parallax_px = 0.0;
            double overlap_ratio = 1.0;
            std::string motion_type = "safety_anchor";
            int width = 0;
            int height = 0;
            std::vector<unsigned char> bgra;
        };

        struct OpenCvEncodeJob
        {
            std::vector<unsigned char> bgra;
            int width = 0;
            int height = 0;
            std::string output_path;
            std::string format;
            int jpeg_quality = 94;
        };

        bool ExtractVideoWithOpenCV(
            const std::string &video_path,
            const std::string &output_dir,
            const video_extractor::VideoExtractOptions &options,
            int source_idx,
            int starting_vid,
            int max_frames_budget,
            video_extractor::VideoSourceSummary &out_summary,
            std::vector<video_extractor::ExtractedFrameRecord> &out_frames,
            std::string &out_error)
        {
            out_error.clear();
            out_frames.clear();
            out_summary = video_extractor::VideoSourceSummary{};
            out_summary.video_path = video_path;
            out_summary.backend = "opencv";

            cv::VideoCapture cap(video_path);
            if (!cap.isOpened())
            {
                out_error = "OpenCV VideoCapture failed to open video: " + video_path;
                return false;
            }
#if CV_VERSION_MAJOR > 4 || (CV_VERSION_MAJOR == 4 && CV_VERSION_MINOR >= 5)
            cap.set(cv::CAP_PROP_ORIENTATION_AUTO, options.apply_display_transform ? 1.0 : 0.0);
            const double meta_rot = cap.get(cv::CAP_PROP_ORIENTATION_META);
            if (options.apply_display_transform && std::isfinite(meta_rot))
            {
                int deg = static_cast<int>(std::llround(meta_rot));
                deg = ((deg % 360) + 360) % 360;
                if (deg == 90 || deg == 180 || deg == 270)
                    out_summary.rotation_cw_deg = deg;
            }
#endif
            double fps = cap.get(cv::CAP_PROP_FPS);
            if (!std::isfinite(fps) || fps <= 0.0)
                fps = 30.0;
            const double frame_count_prop = cap.get(cv::CAP_PROP_FRAME_COUNT);
            const double dur_s = (frame_count_prop > 0.0) ? (frame_count_prop / fps) : 0.0;
            const int raw_w = static_cast<int>(cap.get(cv::CAP_PROP_FRAME_WIDTH));
            const int raw_h = static_cast<int>(cap.get(cv::CAP_PROP_FRAME_HEIGHT));

            const double eff_start = std::max(0.0, options.start_time_sec);
            const double eff_end = (options.end_time_sec > 0.0 && dur_s > 0.0)
                ? std::min(options.end_time_sec, dur_s)
                : (options.end_time_sec > 0.0 ? options.end_time_sec : dur_s);
            const double est_span_s = std::max(0.0, eff_end - eff_start);
            const double est_total_in_range = (est_span_s > 0.0) ? (est_span_s * fps) : 0.0;

            const bool use_target_fps = (options.target_fps > 0.0);
            double eff_target_fps = options.target_fps;
            if (use_target_fps && options.auto_stride_for_max_frames && max_frames_budget > 0 && est_span_s > 0.0)
            {
                if (est_span_s * eff_target_fps > static_cast<double>(max_frames_budget))
                    eff_target_fps = std::max(1e-3, static_cast<double>(max_frames_budget) / est_span_s);
            }
            const double dt = use_target_fps ? (1.0 / eff_target_fps) : 0.0;

            double stride_step = static_cast<double>(std::max(1, options.frame_stride));
            if (!use_target_fps && options.auto_stride_for_max_frames && max_frames_budget > 0 && est_total_in_range > 0.0)
            {
                const double auto_step = est_total_in_range / static_cast<double>(max_frames_budget);
                if (auto_step > stride_step)
                    stride_step = auto_step;
            }

            const bool smart_mode = (options.sampling_mode == "smart_keyframe");
            std::unique_ptr<video_extractor::SmartKeyframeSelector> smart_selector;
            if (smart_mode)
                smart_selector = std::make_unique<video_extractor::SmartKeyframeSelector>(options);
            const bool enable_high_fps_cruise =
                smart_mode &&
                options.frame_stride == 1 &&
                options.target_fps <= 0.0 &&
                fps > 35.0;
            bool cruise_skip_next = false;

            const auto total_t0 = std::chrono::steady_clock::now();
            double decode_s = 0.0;
            double select_s = 0.0;
            double encode_wait_s = 0.0;

            const std::size_t hw_threads = std::max<std::size_t>(1, std::thread::hardware_concurrency());
            const std::size_t num_workers = std::clamp<std::size_t>(hw_threads / 2, 2, 6);
            const std::size_t queue_cap = num_workers * 2;

            std::mutex queue_mtx;
            std::condition_variable cv_not_empty;
            std::condition_variable cv_not_full;
            std::deque<OpenCvEncodeJob> job_queue;
            bool stop_workers = false;
            std::atomic<bool> worker_error{false};
            std::mutex err_mtx;
            std::string worker_error_msg;

            std::vector<std::thread> workers;
            workers.reserve(num_workers);
            for (std::size_t wi = 0; wi < num_workers; ++wi)
            {
                workers.emplace_back([&]() {
                    while (true)
                    {
                        OpenCvEncodeJob job;
                        {
                            std::unique_lock<std::mutex> lock(queue_mtx);
                            cv_not_empty.wait(lock, [&]() {
                                return stop_workers || !job_queue.empty();
                            });
                            if (job_queue.empty() && stop_workers)
                                break;
                            job = std::move(job_queue.front());
                            job_queue.pop_front();
                            cv_not_full.notify_one();
                        }
                        if (worker_error.load(std::memory_order_relaxed))
                            continue;
                        if (!video_extractor::WriteEncodedImageBGRA(
                                job.bgra.data(), job.width, job.height,
                                job.output_path, job.format, job.jpeg_quality))
                        {
                            if (!worker_error.exchange(true))
                            {
                                std::lock_guard<std::mutex> elock(err_mtx);
                                worker_error_msg = "Failed to write extracted frame: " + job.output_path;
                            }
                        }
                    }
                });
            }

            auto joinWorkers = [&]() {
                const auto w0 = std::chrono::steady_clock::now();
                {
                    std::lock_guard<std::mutex> lock(queue_mtx);
                    stop_workers = true;
                }
                cv_not_empty.notify_all();
                for (auto &th : workers)
                {
                    if (th.joinable())
                        th.join();
                }
                workers.clear();
                encode_wait_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
            };

            const std::string ext = (options.image_format == "png") ? "png" : "jpg";
            int raw_idx = 0;
            int in_range_idx = 0;
            int emitted = 0;
            long long last_emitted_win = -1;
            OpenCvPending pending;
            bool write_error = false;
            std::uint32_t out_w_final = static_cast<std::uint32_t>(std::max(0, raw_w));
            std::uint32_t out_h_final = static_cast<std::uint32_t>(std::max(0, raw_h));

            auto flushCandidate = [&](OpenCvPending &cand, bool enforce_min_sharp = true) -> bool {
                if (!cand.has_data) return true;
                if (worker_error.load(std::memory_order_relaxed))
                {
                    write_error = true;
                    return false;
                }
                if (max_frames_budget > 0 && emitted >= max_frames_budget) return true;
                if (enforce_min_sharp && options.min_sharpness_laplacian > 0.0 &&
                    cand.sharpness < options.min_sharpness_laplacian)
                    return true;

                const int vid = starting_vid + emitted;
                char fname_buf[64];
                std::snprintf(fname_buf, sizeof(fname_buf), "frame_%06d.%s", vid, ext.c_str());
                const std::string fname(fname_buf);
                const std::string full_path = (fs::path(output_dir) / fname).string();

                OpenCvEncodeJob job;
                job.bgra = std::move(cand.bgra);
                job.width = cand.width;
                job.height = cand.height;
                job.output_path = full_path;
                job.format = ext;
                job.jpeg_quality = options.jpeg_quality;
                {
                    const auto w0 = std::chrono::steady_clock::now();
                    std::unique_lock<std::mutex> lock(queue_mtx);
                    cv_not_full.wait(lock, [&]() {
                        return job_queue.size() < queue_cap || worker_error.load(std::memory_order_relaxed);
                    });
                    encode_wait_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
                    if (worker_error.load(std::memory_order_relaxed))
                    {
                        write_error = true;
                        return false;
                    }
                    job_queue.push_back(std::move(job));
                }
                cv_not_empty.notify_one();

                const double fx_px = (options.default_fov_deg > 0.0 && options.default_fov_deg < 179.0)
                    ? std::round(video_extractor::ComputeFocalLengthPxFromFov(options.default_fov_deg, cand.width, cand.height) * 100.0) / 100.0
                    : std::round(video_extractor::ComputeFocalLengthPxFromF35(26.0, cand.width, cand.height) * 100.0) / 100.0;
                const int f35 = static_cast<int>(std::llround((fx_px / static_cast<double>(std::max(cand.width, cand.height))) * 36.0));

                out_w_final = static_cast<std::uint32_t>(cand.width);
                out_h_final = static_cast<std::uint32_t>(cand.height);

                video_extractor::ExtractedFrameRecord rec;
                rec.vid = vid;
                rec.source_idx = source_idx;
                rec.raw_idx = cand.raw_idx;
                rec.t_s = std::round(cand.t_s * 1000.0) / 1000.0;
                rec.zoom = 1.0;
                rec.exposure_s = 0.0;
                rec.f35_mm = std::max(1, f35);
                rec.exif_fx_px = fx_px;
                rec.sharpness_laplacian = std::round(cand.sharpness * 100.0) / 100.0;
                rec.parallax_px = std::round(cand.parallax_px * 100.0) / 100.0;
                rec.overlap_ratio = std::round(cand.overlap_ratio * 10000.0) / 10000.0;
                rec.motion_type = cand.motion_type.empty() ? "safety_anchor" : cand.motion_type;
                rec.width = out_w_final;
                rec.height = out_h_final;
                rec.file = fname;
                rec.full_path = full_path;
                out_frames.push_back(std::move(rec));
                ++emitted;
                return true;
            };

            cv::Mat frame_bgr, frame_bgra;
            while (cap.grab())
            {
                double t_s = cap.get(cv::CAP_PROP_POS_MSEC) * 0.001;
                if (!std::isfinite(t_s) || (raw_idx > 0 && t_s <= 0.0))
                    t_s = static_cast<double>(raw_idx) / fps;

                if (options.end_time_sec > 0.0 && t_s > options.end_time_sec + 1e-6)
                    break;

                if (t_s >= eff_start - 1e-6)
                {
                    const long long win_idx = use_target_fps
                        ? static_cast<long long>(std::floor((t_s - eff_start) / dt + 1e-9))
                        : static_cast<long long>(std::floor(static_cast<double>(in_range_idx) / stride_step + 1e-9));

                    if (!smart_mode && options.sharpest_in_window && pending.has_data && win_idx > pending.win_idx)
                    {
                        if (!flushCandidate(pending))
                            break;
                        pending.has_data = false;
                        if (max_frames_budget > 0 && emitted >= max_frames_budget)
                            break;
                    }

                    const bool cruise_skip = enable_high_fps_cruise &&
                                             cruise_skip_next &&
                                             !smart_selector->ShouldPreferFullRate();
                    if (cruise_skip)
                        cruise_skip_next = false;

                    const bool need_decode = !cruise_skip && (
                        smart_mode
                        || options.sharpest_in_window
                        || (win_idx > last_emitted_win && (max_frames_budget <= 0 || emitted < max_frames_budget)));

                    const auto dec_t0 = std::chrono::steady_clock::now();
                    if (need_decode && cap.retrieve(frame_bgr) && !frame_bgr.empty())
                    {
                        if (frame_bgr.channels() == 3)
                            cv::cvtColor(frame_bgr, frame_bgra, cv::COLOR_BGR2BGRA);
                        else if (frame_bgr.channels() == 1)
                            cv::cvtColor(frame_bgr, frame_bgra, cv::COLOR_GRAY2BGRA);
                        else
                            frame_bgra = frame_bgr;

                        if (!frame_bgra.isContinuous())
                            frame_bgra = frame_bgra.clone();

                        int cur_w = frame_bgra.cols;
                        int cur_h = frame_bgra.rows;
                        const std::size_t nbytes = static_cast<std::size_t>(cur_w) * static_cast<std::size_t>(cur_h) * 4U;
                        std::vector<unsigned char> bgra(nbytes);
                        if (nbytes > 0)
                            std::memcpy(bgra.data(), frame_bgra.data, nbytes);
                        video_extractor::ResizeBGRAIfNeeded(bgra, cur_w, cur_h, options.max_image_edge);
                        const auto sel_t0 = std::chrono::steady_clock::now();
                        decode_s += std::chrono::duration<double>(sel_t0 - dec_t0).count();

                        if (smart_mode)
                        {
                            video_extractor::SmartCandidateFrame sc;
                            sc.raw_idx = raw_idx;
                            sc.t_s = t_s;
                            sc.width = cur_w;
                            sc.height = cur_h;
                            sc.bgra = std::move(bgra);
                            std::vector<video_extractor::SmartEmittedFrame> ready;
                            smart_selector->PushFrame(std::move(sc), ready);
                            if (enable_high_fps_cruise)
                                cruise_skip_next = !smart_selector->ShouldPreferFullRate();
                            select_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - sel_t0).count();
                            bool stop_loop = false;
                            for (auto &sf : ready)
                            {
                                OpenCvPending imm;
                                imm.has_data = true;
                                imm.raw_idx = sf.raw_idx;
                                imm.t_s = sf.t_s;
                                imm.sharpness = sf.sharpness_laplacian;
                                imm.parallax_px = sf.parallax_px;
                                imm.overlap_ratio = sf.overlap_ratio;
                                imm.motion_type = std::move(sf.motion_type);
                                imm.width = sf.width;
                                imm.height = sf.height;
                                imm.bgra = std::move(sf.bgra);
                                if (!flushCandidate(imm, false))
                                {
                                    stop_loop = true;
                                    break;
                                }
                                if (max_frames_budget > 0 && emitted >= max_frames_budget)
                                {
                                    stop_loop = true;
                                    break;
                                }
                            }
                            if (stop_loop)
                                break;
                        }
                        else
                        {
                            double sharpness = 0.0;
                            if (options.sharpest_in_window || options.min_sharpness_laplacian > 0.0)
                                sharpness = video_extractor::ComputeLaplacianVarianceBGRA(bgra.data(), cur_w, cur_h, cur_w * 4);

                            if (options.sharpest_in_window)
                            {
                                if (!pending.has_data || win_idx > pending.win_idx || sharpness > pending.sharpness)
                                {
                                    pending.has_data = true;
                                    pending.win_idx = win_idx;
                                    pending.raw_idx = raw_idx;
                                    pending.t_s = t_s;
                                    pending.sharpness = sharpness;
                                    pending.width = cur_w;
                                    pending.height = cur_h;
                                    pending.bgra = std::move(bgra);
                                }
                            }
                            else
                            {
                                OpenCvPending imm;
                                imm.has_data = true;
                                imm.win_idx = win_idx;
                                imm.raw_idx = raw_idx;
                                imm.t_s = t_s;
                                imm.sharpness = sharpness;
                                imm.width = cur_w;
                                imm.height = cur_h;
                                imm.bgra = std::move(bgra);
                                const int before = emitted;
                                if (!flushCandidate(imm))
                                    break;
                                if (emitted > before)
                                    last_emitted_win = win_idx;
                                if (max_frames_budget > 0 && emitted >= max_frames_budget)
                                    break;
                            }
                        }
                    }
                    ++in_range_idx;
                }
                ++raw_idx;
            }

            if (smart_mode && smart_selector && !write_error &&
                (max_frames_budget <= 0 || emitted < max_frames_budget))
            {
                std::vector<video_extractor::SmartEmittedFrame> tail_ready;
                smart_selector->Finish(tail_ready);
                for (auto &sf : tail_ready)
                {
                    if (max_frames_budget > 0 && emitted >= max_frames_budget)
                        break;
                    OpenCvPending imm;
                    imm.has_data = true;
                    imm.raw_idx = sf.raw_idx;
                    imm.t_s = sf.t_s;
                    imm.sharpness = sf.sharpness_laplacian;
                    imm.parallax_px = sf.parallax_px;
                    imm.overlap_ratio = sf.overlap_ratio;
                    imm.motion_type = std::move(sf.motion_type);
                    imm.width = sf.width;
                    imm.height = sf.height;
                    imm.bgra = std::move(sf.bgra);
                    if (!flushCandidate(imm, false))
                        break;
                }
            }
            if (!smart_mode && options.sharpest_in_window && pending.has_data && (max_frames_budget <= 0 || emitted < max_frames_budget) && !write_error)
            {
                flushCandidate(pending);
                pending.has_data = false;
            }
            joinWorkers();
            if (worker_error.load(std::memory_order_relaxed))
            {
                std::lock_guard<std::mutex> elock(err_mtx);
                out_error = worker_error_msg.empty() ? "Worker thread failed while encoding frames" : worker_error_msg;
                return false;
            }
            if (write_error)
                return false;

            const double total_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - total_t0).count();
            const double raw_fps_eff = total_s > 1e-6 ? (static_cast<double>(raw_idx) / total_s) : 0.0;
            std::fprintf(stderr,
                         "[PoSDKVideoExtractor][OpenCV] decode_s=%.3f select_s=%.3f encode_wait_s=%.3f total_s=%.3f "
                         "raw_frames=%d raw_fps=%.1f emitted_frames=%d workers=%zu high_fps_cruise=%d\n",
                         decode_s, select_s, encode_wait_s, total_s,
                         raw_idx, raw_fps_eff, emitted, num_workers,
                         enable_high_fps_cruise ? 1 : 0);

            out_summary.duration_s = std::round((dur_s > 0.0 ? dur_s : (static_cast<double>(raw_idx) / fps)) * 100.0) / 100.0;
            out_summary.fps = std::round(fps * 1000.0) / 1000.0;
            out_summary.raw_width = static_cast<std::uint32_t>(std::max(0, raw_w));
            out_summary.raw_height = static_cast<std::uint32_t>(std::max(0, raw_h));
            out_summary.output_width = out_w_final;
            out_summary.output_height = out_h_final;
            out_summary.raw_frames = raw_idx;
            return !out_frames.empty();
        }

        bool WriteFrameMapJson(
            const fs::path &json_path,
            const video_extractor::VideoExtractOptions &options,
            const std::vector<video_extractor::VideoSourceSummary> &summaries,
            const std::vector<video_extractor::ExtractedFrameRecord> &frames)
        {
            std::ofstream ofs(json_path);
            if (!ofs.is_open())
                return false;

            const auto &primary = summaries.empty() ? video_extractor::VideoSourceSummary{} : summaries.front();
            const std::string mov_name = primary.video_path.empty()
                ? ""
                : fs::path(primary.video_path).filename().string();
            int total_raw_frames = 0;
            int total_live_meta = 0;
            double total_dur = 0.0;
            for (const auto &s : summaries)
            {
                total_raw_frames += s.raw_frames;
                total_live_meta += s.live_meta_count;
                total_dur += s.duration_s;
            }

            ofs << std::fixed << std::setprecision(4);
            ofs << "{\n";
            ofs << "  \"mov\": \"" << JsonEscape(mov_name) << "\",\n";
            ofs << "  \"backend\": \"" << JsonEscape(primary.backend) << "\",\n";
            ofs << "  \"sampling_mode\": \"" << JsonEscape(options.sampling_mode) << "\",\n";
            ofs << "  \"keyframe_preset\": \"" << JsonEscape(options.keyframe_preset) << "\",\n";
            ofs << "  \"image_format\": \"" << JsonEscape(options.image_format) << "\",\n";
            ofs << "  \"jpeg_quality\": " << options.jpeg_quality << ",\n";
            ofs << "  \"max_image_edge\": " << options.max_image_edge << ",\n";
            ofs << "  \"apply_display_transform\": " << (options.apply_display_transform ? "true" : "false") << ",\n";
            ofs << "  \"make\": \"" << JsonEscape(primary.make) << "\",\n";
            ofs << "  \"model\": \"" << JsonEscape(primary.model) << "\",\n";
            ofs << "  \"software\": \"" << JsonEscape(primary.software) << "\",\n";
            ofs << "  \"width\": " << (primary.output_width > 0 ? primary.output_width : primary.raw_width) << ",\n";
            ofs << "  \"height\": " << (primary.output_height > 0 ? primary.output_height : primary.raw_height) << ",\n";
            ofs << "  \"fps\": " << primary.fps << ",\n";
            ofs << "  \"raw_frames\": " << total_raw_frames << ",\n";
            ofs << "  \"stride\": " << options.frame_stride << ",\n";
            ofs << "  \"target_fps\": " << options.target_fps << ",\n";
            ofs << "  \"keyframes\": " << frames.size() << ",\n";
            ofs << "  \"duration_s\": " << total_dur << ",\n";
            ofs << "  \"live_meta_count\": " << total_live_meta << ",\n";
            ofs << "  \"sources\": [\n";
            for (std::size_t i = 0; i < summaries.size(); ++i)
            {
                const auto &s = summaries[i];
                ofs << "    {\"video_path\": \"" << JsonEscape(s.video_path) << "\", "
                    << "\"backend\": \"" << JsonEscape(s.backend) << "\", "
                    << "\"raw_frames\": " << s.raw_frames << ", "
                    << "\"fps\": " << s.fps << ", "
                    << "\"duration_s\": " << s.duration_s << ", "
                    << "\"width\": " << s.output_width << ", "
                    << "\"height\": " << s.output_height << ", "
                    << "\"rotation_cw_deg\": " << s.rotation_cw_deg << "}";
                ofs << (i + 1 < summaries.size() ? ",\n" : "\n");
            }
            ofs << "  ],\n";
            ofs << "  \"frames\": [\n";
            for (std::size_t i = 0; i < frames.size(); ++i)
            {
                const auto &f = frames[i];
                ofs << "    {\"vid\": " << f.vid
                    << ", \"source_idx\": " << f.source_idx
                    << ", \"raw_idx\": " << f.raw_idx
                    << ", \"t_s\": " << f.t_s
                    << ", \"zoom\": " << f.zoom
                    << ", \"f35_mm\": " << f.f35_mm
                    << ", \"exif_fx_px\": " << f.exif_fx_px
                    << ", \"sharpness_laplacian\": " << f.sharpness_laplacian
                    << ", \"parallax_px\": " << f.parallax_px
                    << ", \"overlap_ratio\": " << f.overlap_ratio
                    << ", \"motion_type\": \"" << JsonEscape(f.motion_type) << "\""
                    << ", \"width\": " << f.width
                    << ", \"height\": " << f.height
                    << ", \"file\": \"" << JsonEscape(f.file) << "\"}";
                ofs << (i + 1 < frames.size() ? ",\n" : "\n");
            }
            ofs << "  ]\n";
            ofs << "}\n";
            ofs.close();
            return ofs.good();
        }
    } // namespace

    MethodPoSDKVideoExtractor::MethodPoSDKVideoExtractor()
    {
        required_package_["data_video"] = nullptr;
        output_types_ = {"data_images", "data_camera_models"};
        // Seed standalone defaults matching posdk_video_extractor.ini so dynamic
        // Marketplace loads have valid options even before SetConfigPath().
        method_options_["sampling_mode"] = "all";
        method_options_["keyframe_preset"] = "balanced";
        method_options_["kf_min_parallax_px"] = "0.0";
        method_options_["kf_min_overlap_ratio"] = "0.0";
        method_options_["kf_max_time_gap_sec"] = "0.0";
        method_options_["kf_sharpness_window"] = "0";
        method_options_["frame_stride"] = "1";
        method_options_["target_fps"] = "0.0";
        method_options_["max_frames"] = "0";
        method_options_["auto_stride_for_max_frames"] = "true";
        method_options_["start_time_sec"] = "0.0";
        method_options_["end_time_sec"] = "0.0";
        method_options_["image_format"] = "jpg";
        method_options_["jpeg_quality"] = "94";
        method_options_["max_image_edge"] = "0";
        method_options_["sharpest_in_window"] = "false";
        method_options_["min_sharpness_laplacian"] = "0.0";
        method_options_["preserve_timed_exif"] = "true";
        method_options_["apply_display_transform"] = "true";
        method_options_["default_fov_deg"] = "0.0";
        method_options_["video_path"] = "";
        method_options_["output_subdir"] = "extracted_frames";
        InitializeDefaultConfigPath();
    }

    video_extractor::VideoExtractOptions MethodPoSDKVideoExtractor::LoadOptions() const
    {
        video_extractor::VideoExtractOptions opt;
        std::string sm = LowerAscii(GetOptionAsString("sampling_mode", "all"));
        if (sm != "all" && sm != "uniform" && sm != "smart_keyframe")
            sm = "all";
        opt.sampling_mode = sm;

        std::string kp = LowerAscii(GetOptionAsString("keyframe_preset", "balanced"));
        if (kp != "dense" && kp != "balanced" && kp != "compact")
            kp = "balanced";
        opt.keyframe_preset = kp;

        opt.kf_min_parallax_px = std::max(0.0, GetOptionAsDouble("kf_min_parallax_px", 0.0));
        opt.kf_min_overlap_ratio = std::clamp(GetOptionAsDouble("kf_min_overlap_ratio", 0.0), 0.0, 0.99);
        opt.kf_max_time_gap_sec = std::max(0.0, GetOptionAsDouble("kf_max_time_gap_sec", 0.0));
        opt.kf_sharpness_window = std::clamp(GetOptionAsInt("kf_sharpness_window", 0), 0, 30);

        opt.frame_stride = std::max(1, GetOptionAsInt("frame_stride", 1));
        opt.target_fps = std::max(0.0, GetOptionAsDouble("target_fps", 0.0));
        opt.max_frames = std::max(0, GetOptionAsInt("max_frames", 0));
        opt.auto_stride_for_max_frames = GetOptionAsBool("auto_stride_for_max_frames", true);
        opt.start_time_sec = std::max(0.0, GetOptionAsDouble("start_time_sec", 0.0));
        opt.end_time_sec = std::max(0.0, GetOptionAsDouble("end_time_sec", 0.0));

        std::string fmt = LowerAscii(GetOptionAsString("image_format", "jpg"));
        if (fmt == "jpeg") fmt = "jpg";
        if (fmt != "jpg" && fmt != "png") fmt = "jpg";
        opt.image_format = fmt;

        opt.jpeg_quality = std::clamp(GetOptionAsInt("jpeg_quality", 94), 1, 100);
        opt.max_image_edge = std::max(0, GetOptionAsInt("max_image_edge", 0));
        opt.sharpest_in_window = GetOptionAsBool("sharpest_in_window", false);
        opt.min_sharpness_laplacian = std::max(0.0, GetOptionAsDouble("min_sharpness_laplacian", 0.0));
        opt.preserve_timed_exif = GetOptionAsBool("preserve_timed_exif", true);
        opt.apply_display_transform = GetOptionAsBool("apply_display_transform", true);
        opt.default_fov_deg = std::max(0.0, GetOptionAsDouble("default_fov_deg", 0.0));
        return opt;
    }

    Interface::DataPtr MethodPoSDKVideoExtractor::Run()
    {
        log_level_ = GetOptionAsIndexT("log_level", 0);
        if (SHOULD_LOG(DEBUG))
            DisplayConfigInfo();

        const auto started = std::chrono::steady_clock::now();
        const video_extractor::VideoExtractOptions opt = LoadOptions();
        if (opt.end_time_sec > 0.0 && opt.end_time_sec <= opt.start_time_sec)
        {
            LOG_ERROR_ZH << "[PoSDKVideoExtractor] end_time_sec 必须大于 start_time_sec";
            LOG_ERROR_EN << "[PoSDKVideoExtractor] end_time_sec must be greater than start_time_sec";
            return nullptr;
        }

        const bool enable_prof = GetOptionAsBool("enable_profiling", true);
        POSDK_START(enable_prof, "time");
        PROFILER_STAGE("Video Frame Extraction");

        // Resolve input data_video: required_package_ -> prior_info_ -> video_path fallback
        DataPtr video_data = nullptr;
        if (auto it = required_package_.find("data_video"); it != required_package_.end() && it->second)
        {
            auto vp = GetDataPtr<VideoPaths>(it->second);
            if (vp && !vp->empty())
                video_data = it->second;
        }
        if (!video_data)
        {
            if (auto it = prior_info_.find("data_video"); it != prior_info_.end() && it->second)
            {
                auto vp = GetDataPtr<VideoPaths>(it->second);
                if (vp && !vp->empty())
                {
                    required_package_["data_video"] = it->second;
                    video_data = it->second;
                }
            }
        }
        if (!video_data)
        {
            std::string fallback_path = GetOptionAsPath("video_path", "", "");
            if (fallback_path.empty())
                fallback_path = GetOptionAsString("video_path", "");
            if (!fallback_path.empty())
            {
                auto created = FactoryData::Create("data_video");
                std::error_code ec;
                const std::string load_type = fs::is_directory(fallback_path, ec) ? "folder" : fs::path(fallback_path).extension().string();
                if (created && created->Load(fallback_path, load_type))
                {
                    auto vp = GetDataPtr<VideoPaths>(created);
                    if (vp && !vp->empty())
                    {
                        required_package_["data_video"] = created;
                        video_data = created;
                    }
                }
            }
        }
        if (!video_data)
        {
            LOG_ERROR_ZH << "[PoSDKVideoExtractor] 未找到有效视频源：请连接 data_video 或配置 video_path";
            LOG_ERROR_EN << "[PoSDKVideoExtractor] No valid video source: connect data_video or configure video_path";
            return nullptr;
        }

        auto video_paths = GetDataPtr<VideoPaths>(video_data);
        std::vector<VideoSource *> active_sources;
        for (auto &vs : *video_paths)
        {
            if (vs.valid && !vs.video_path.empty())
                active_sources.push_back(&vs);
        }
        if (active_sources.empty())
        {
            LOG_ERROR_ZH << "[PoSDKVideoExtractor] data_video 中没有有效的视频条目";
            LOG_ERROR_EN << "[PoSDKVideoExtractor] No valid video entries in data_video";
            return nullptr;
        }

        std::string output_subdir = GetOptionAsString("output_subdir", "extracted_frames");
        if (output_subdir.empty())
            output_subdir = "extracted_frames";
        fs::path out_dir(output_subdir);
        if (!out_dir.is_absolute())
            out_dir = fs::path(OutputDirectoryManager::GetOutputBaseDirectory()) / out_dir;

        std::error_code ec;
        fs::create_directories(out_dir, ec);
        if (ec)
        {
            LOG_ERROR_ZH << "[PoSDKVideoExtractor] 无法创建输出目录: " << out_dir.string();
            LOG_ERROR_EN << "[PoSDKVideoExtractor] Failed to create output directory: " << out_dir.string();
            return nullptr;
        }

        // Remove stale frame_* files and frame_map.json from previous extraction in same dir
        for (const auto &entry : fs::directory_iterator(out_dir, ec))
        {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            const std::string fname = entry.path().filename().string();
            if (fname == "frame_map.json" || fname == "cofem_video_closed_loop.json" ||
                (fname.rfind("frame_", 0) == 0 && (entry.path().extension() == ".jpg" || entry.path().extension() == ".png")))
            {
                fs::remove(entry.path(), ec);
            }
        }

        std::vector<video_extractor::VideoSourceSummary> summaries;
        std::vector<video_extractor::ExtractedFrameRecord> all_frames;
        for (std::size_t sidx = 0; sidx < active_sources.size(); ++sidx)
        {
            VideoSource *vs = active_sources[sidx];
            int budget = 0;
            if (opt.max_frames > 0)
            {
                const int remaining = opt.max_frames - static_cast<int>(all_frames.size());
                if (remaining <= 0)
                    break;
                if (active_sources.size() == 1)
                    budget = remaining;
                else
                {
                    const int rem_sources = static_cast<int>(active_sources.size() - sidx);
                    budget = std::max(1, (remaining + rem_sources - 1) / rem_sources);
                }
            }

            video_extractor::VideoSourceSummary summary;
            std::vector<video_extractor::ExtractedFrameRecord> frames;
            std::string err;
            bool ok = false;
#ifdef __APPLE__
            const char *forced_backend = std::getenv("POSDK_VIDEO_EXTRACTOR_BACKEND");
            if (!forced_backend || std::string(forced_backend) != "opencv")
            {
                ok = video_extractor::ExtractVideoWithAVFoundation(
                    vs->video_path, out_dir.string(), opt,
                    static_cast<int>(sidx), static_cast<int>(all_frames.size()),
                    budget, summary, frames, err);
                if (!ok)
                {
                    LOG_WARNING_EN << "[PoSDKVideoExtractor] AVFoundation failed (" << err
                                   << "), falling back to OpenCV VideoCapture for " << vs->video_path;
                }
            }
#endif
            if (!ok)
            {
                ok = ExtractVideoWithOpenCV(
                    vs->video_path, out_dir.string(), opt,
                    static_cast<int>(sidx), static_cast<int>(all_frames.size()),
                    budget, summary, frames, err);
            }
            if (!ok)
            {
                LOG_ERROR_ZH << "[PoSDKVideoExtractor] 视频拆帧失败: " << vs->video_path << " (" << err << ")";
                LOG_ERROR_EN << "[PoSDKVideoExtractor] Failed to extract frames from " << vs->video_path << ": " << err;
                continue;
            }

            if (vs->duration_seconds <= 0.0) vs->duration_seconds = summary.duration_s;
            if (vs->nominal_fps <= 0.0) vs->nominal_fps = summary.fps;
            if (vs->width == 0) vs->width = summary.output_width;
            if (vs->height == 0) vs->height = summary.output_height;

            summaries.push_back(std::move(summary));
            all_frames.insert(all_frames.end(),
                              std::make_move_iterator(frames.begin()),
                              std::make_move_iterator(frames.end()));
        }

        if (all_frames.empty())
        {
            LOG_ERROR_ZH << "[PoSDKVideoExtractor] 未提取到任何有效帧";
            LOG_ERROR_EN << "[PoSDKVideoExtractor] No frames extracted";
            return nullptr;
        }

        auto images_data = FactoryData::Create("data_images");
        auto cameras_data = FactoryData::Create("data_camera_models");
        auto *images_ptr = static_cast<ImagePaths *>(images_data->GetData());
        auto *cameras_ptr = static_cast<CameraModels *>(cameras_data->GetData());
        images_ptr->reserve(all_frames.size());

        std::vector<double> fxs;
        fxs.reserve(all_frames.size());
        bool same_size = true;
        const std::uint32_t w0 = all_frames.front().width;
        const std::uint32_t h0 = all_frames.front().height;
        double min_fx = all_frames.front().exif_fx_px;
        double max_fx = all_frames.front().exif_fx_px;
        for (const auto &f : all_frames)
        {
            images_ptr->emplace_back(f.full_path, true);
            fxs.push_back(f.exif_fx_px);
            if (f.width != w0 || f.height != h0)
                same_size = false;
            min_fx = std::min(min_fx, f.exif_fx_px);
            max_fx = std::max(max_fx, f.exif_fx_px);
        }

        const bool uniform_camera = same_size && ((max_fx - min_fx) <= 1e-2);
        if (uniform_camera)
        {
            std::vector<double> sorted_fx = fxs;
            std::nth_element(sorted_fx.begin(), sorted_fx.begin() + sorted_fx.size() / 2, sorted_fx.end());
            const double fx_med = sorted_fx[sorted_fx.size() / 2];

            CameraModel cam;
            cam.SetPrimaryRepresentation(PrimaryCameraRepresentation::CLASSIC);
            cam.MutableClassicIntrinsics().SetCameraIntrinsics(
                fx_med, fx_med, 0.5 * static_cast<double>(w0), 0.5 * static_cast<double>(h0),
                w0, h0, {}, {}, CameraModelType::PINHOLE);
            cam.MutableClassicIntrinsics().SetClassicSpec(ClassicCameraSpec::PINHOLE);
            cam.SetCameraMake(all_frames.front().make);
            cam.SetCameraModelName(all_frames.front().model);
            cam.SetSerialNumber("posdk_video_shared");
            const auto cid = cameras_ptr->AddCamera(cam);
            for (const auto &f : all_frames)
                cameras_ptr->SetViewCameraMapping(static_cast<ViewId>(f.vid), cid);
        }
        else
        {
            for (const auto &f : all_frames)
            {
                CameraModel cam;
                cam.SetPrimaryRepresentation(PrimaryCameraRepresentation::CLASSIC);
                cam.MutableClassicIntrinsics().SetCameraIntrinsics(
                    f.exif_fx_px, f.exif_fx_px,
                    0.5 * static_cast<double>(f.width), 0.5 * static_cast<double>(f.height),
                    f.width, f.height, {}, {}, CameraModelType::PINHOLE);
                cam.MutableClassicIntrinsics().SetClassicSpec(ClassicCameraSpec::PINHOLE);
                cam.SetCameraMake(f.make);
                cam.SetCameraModelName(f.model);
                cam.SetSerialNumber("posdk_video_view_" + std::to_string(f.vid));
                const auto cid = cameras_ptr->AddCamera(cam);
                cameras_ptr->SetViewCameraMapping(static_cast<ViewId>(f.vid), cid);
            }
        }

        const fs::path frame_map_path = out_dir / "frame_map.json";
        if (!WriteFrameMapJson(frame_map_path, opt, summaries, all_frames))
        {
            LOG_WARNING_EN << "[PoSDKVideoExtractor] Failed to write frame_map.json at " << frame_map_path.string();
        }

        // Weakly associate data_camera_models with this extraction's frames directory and data_images
        // so Stage-2 bridge rescue in PoSDKPreprocessor synchronizes cameras even when workflows
        // route data_camera_models directly to downstream SfM nodes without passing through preprocessor.
        // Resolved optionally at runtime via dlsym so this plugin stays compatible with older PoMVG v3.0.0 hosts.
#if defined(__APPLE__)
        {
            using RegisterFn = void (*)(
                const std::string &,
                const void *,
                std::weak_ptr<void>,
                PoSDK::types::CameraModels *);
            static RegisterFn fn = reinterpret_cast<RegisterFn>(dlsym(
                RTLD_DEFAULT,
                "_ZN5PoSDK5types34RegisterVideoCompanionCameraModelsERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEPKvNS1_8weak_ptrIvEEPNS0_12CameraModelsE"));
            if (fn != nullptr)
                fn(out_dir.string(), images_data.get(), cameras_data, cameras_ptr);
        }
#endif

        PROFILER_END();
        const double wall_s = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - started).count();

        LOG_INFO_ZH << "[PoSDKVideoExtractor] 拆帧完成: 共提取 " << all_frames.size()
                    << " 帧 (" << w0 << "x" << h0
                    << ", 采样=" << opt.sampling_mode
                    << (opt.sampling_mode == "smart_keyframe" ? ("/" + opt.keyframe_preset) : "")
                    << ", 相机模式=" << (uniform_camera ? "shared" : "per-view")
                    << ", fx=[" << min_fx << ".." << max_fx << "]"
                    << "), 输出目录=" << out_dir.string()
                    << ", 耗时=" << wall_s << "s";
        LOG_INFO_EN << "[PoSDKVideoExtractor] Extracted " << all_frames.size()
                    << " frames (" << w0 << "x" << h0
                    << ", sampling=" << opt.sampling_mode
                    << (opt.sampling_mode == "smart_keyframe" ? ("/" + opt.keyframe_preset) : "")
                    << ", camera=" << (uniform_camera ? "shared" : "per-view")
                    << ", fx=[" << min_fx << ".." << max_fx << "]"
                    << ") to " << out_dir.string()
                    << " in " << wall_s << "s";

        ClearOutputPackage();
        AddOutputDataPtr(images_data, "data_images");
        AddOutputDataPtr(cameras_data, "data_camera_models");

        auto result_package = std::make_shared<DataPackage>();
        result_package->AddData("data_images", images_data);
        result_package->AddData("data_camera_models", cameras_data);
        return result_package;
    }

REGISTRATION_PLUGIN(MethodPoSDKVideoExtractor, "posdk_video_extractor")
} // namespace PoSDKPlugin
