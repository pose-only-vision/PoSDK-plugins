#include "smart_keyframe_selector.hpp"

#include <opencv2/calib3d.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/video/tracking.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace PoSDK::video_extractor
{
    namespace
    {
        constexpr int kGridRows = 4;
        constexpr int kGridCols = 4;
        constexpr int kMaxCornersPerCell = 12;
        constexpr int kLkWinSize = 15;
        constexpr int kLkMaxLevel = 3;
        constexpr int kLkMaxIters = 20;
        constexpr double kLkEps = 0.03;

        std::string LowerAsciiCopy(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        int PopCount16(unsigned int mask)
        {
            int count = 0;
            while (mask)
            {
                count += static_cast<int>(mask & 1U);
                mask >>= 1U;
            }
            return count;
        }

        double ComputeLaplacianVarianceGray(const cv::Mat &gray)
        {
            if (gray.empty() || gray.cols < 3 || gray.rows < 3)
                return 0.0;
            cv::Mat lap;
            cv::Laplacian(gray, lap, CV_16S);
            std::int64_t sum = 0;
            std::int64_t sq_sum = 0;
            const int rows = lap.rows;
            const int cols = lap.cols;
            for (int y = 0; y < rows; ++y)
            {
                const int16_t *row = lap.ptr<int16_t>(y);
                for (int x = 0; x < cols; ++x)
                {
                    const std::int64_t v = static_cast<std::int64_t>(row[x]);
                    sum += v;
                    sq_sum += v * v;
                }
            }
            const double n = static_cast<double>(
                static_cast<std::int64_t>(rows) * static_cast<std::int64_t>(cols));
            const double mean = static_cast<double>(sum) / n;
            const double var = static_cast<double>(sq_sum) / n - mean * mean;
            return var > 0.0 ? var : 0.0;
        }

        void BuildAnalysisGray(const unsigned char *bgra,
                               int w,
                               int h,
                               int max_edge,
                               cv::Mat &out_gray,
                               double &out_scale_to_output)
        {
            const cv::Mat src(h, w, CV_8UC4, const_cast<unsigned char *>(bgra));
            cv::Mat gray_full;
            cv::cvtColor(src, gray_full, cv::COLOR_BGRA2GRAY);
            const int longest = std::max(w, h);
            if (max_edge > 0 && longest > max_edge)
            {
                const double scale = static_cast<double>(max_edge) / static_cast<double>(longest);
                const int nw = std::max(32, static_cast<int>(std::llround(w * scale)));
                const int nh = std::max(32, static_cast<int>(std::llround(h * scale)));
                cv::resize(gray_full, out_gray, cv::Size(nw, nh), 0.0, 0.0, cv::INTER_AREA);
                out_scale_to_output = static_cast<double>(longest) /
                                      static_cast<double>(std::max(nw, nh));
            }
            else
            {
                out_gray = std::move(gray_full);
                out_scale_to_output = 1.0;
            }
        }

        double Quantile(std::vector<double> &vals, double q)
        {
            if (vals.empty())
                return 0.0;
            q = std::clamp(q, 0.0, 1.0);
            const std::size_t idx = static_cast<std::size_t>(
                std::llround(q * static_cast<double>(vals.size() - 1)));
            std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(idx), vals.end());
            return vals[idx];
        }

        struct TrackMetrics
        {
            int surviving = 0;
            double overlap_ratio = 1.0;
            double grid_coverage = 1.0;
            double parallax_px = 0.0;
            double total_flow_px = 0.0;
            bool tracking_ok = true;
        };

        struct BufferedFrame
        {
            int raw_idx = 0;
            double t_s = 0.0;
            double exposure_s = 0.02;
            double zoom = 1.0;
            int width = 0;
            int height = 0;
            std::shared_ptr<std::vector<unsigned char>> bgra;
            std::shared_ptr<RawFrameBuffer> raw;
            bool prefer_raw_emit = false;
            cv::Mat ana_gray;
            double scale_to_output = 1.0;
            double sharpness_analysis = 0.0;
            double sharpness_full = -1.0;
            TrackMetrics metrics;
            bool is_safe = false;
        };
    } // namespace

    struct SmartKeyframeSelector::Impl
    {
        SmartKeyframeConfig cfg;
        bool has_anchor = false;
        int anchor_raw_idx = -1;
        double anchor_t_s = 0.0;
        int anchor_out_longest = 0;

        cv::Mat prev_gray;
        std::vector<cv::Mat> prev_pyr;
        std::vector<cv::Point2f> prev_pts;
        std::vector<cv::Point2f> alive_anchor_pts;
        std::vector<int> alive_anchor_cells;
        int initial_track_count = 0;
        int anchor_active_cells = 0;

        bool in_sharpness_window = false;
        std::string window_trigger_reason = "safety_anchor";
        std::vector<BufferedFrame> window_candidates;

        std::deque<BufferedFrame> recent_safe_ring;
        std::optional<BufferedFrame> last_safe_frame;
        std::optional<BufferedFrame> best_initial_fallback;

        double prof_lap_s = 0.0;
        double prof_seed_s = 0.0;
        double prof_pyr_s = 0.0;
        double prof_klt_s = 0.0;
        double prof_ransac_s = 0.0;
        double prof_cap_s = 0.0;
        int prof_frames = 0;
        int prof_seeds = 0;
        int prof_ransac_calls = 0;
        int prof_ransac_skipped = 0;
        int prof_cap_calls = 0;

        explicit Impl(const VideoExtractOptions &options)
            : cfg(SmartKeyframeSelector::ResolveConfig(options))
        {
        }

        double EffectiveMinParallaxPx(int longest_edge) const
        {
            if (cfg.min_parallax_px_override > 0.0)
                return cfg.min_parallax_px_override;
            return cfg.min_parallax_frac * static_cast<double>(std::max(1, longest_edge));
        }

        double EffectiveRotationFlowPx(int longest_edge) const
        {
            return cfg.rotation_flow_frac * static_cast<double>(std::max(1, longest_edge));
        }

        double GetFullSharpness(BufferedFrame &bf) const
        {
            if (bf.sharpness_full < 0.0)
            {
                if ((!bf.bgra || bf.bgra->empty()) && bf.raw && !bf.raw->empty())
                {
                    std::vector<unsigned char> mat_bgra;
                    int mw = 0, mh = 0;
                    if (MaterializeRawFrameToUprightBGRA(*bf.raw, 0, mat_bgra, mw, mh))
                    {
                        // Note: bf.width / bf.height are already upright target dimensions
                        // (post-max_image_edge). Resize to match if needed.
                        if (bf.width > 0 && bf.height > 0 && (mw != bf.width || mh != bf.height))
                            ResizeBGRAIfNeeded(mat_bgra, mw, mh, std::max(bf.width, bf.height));
                        bf.bgra = std::make_shared<std::vector<unsigned char>>(std::move(mat_bgra));
                        bf.width = mw;
                        bf.height = mh;
                    }
                }
                bf.sharpness_full = (bf.bgra && !bf.bgra->empty())
                    ? ComputeLaplacianVarianceBGRA(
                          bf.bgra->data(), bf.width, bf.height, bf.width * 4)
                    : bf.sharpness_analysis;
            }
            return bf.sharpness_full;
        }

        bool PassesMinSharpness(BufferedFrame &bf) const
        {
            if (cfg.min_sharpness_laplacian <= 0.0)
                return true;
            return GetFullSharpness(bf) >= cfg.min_sharpness_laplacian;
        }

        void SeedAnchorFeatures(const cv::Mat &gray)
        {
            const auto _st0 = std::chrono::steady_clock::now();
            ++prof_seeds;
            prev_gray = gray.clone();
            prev_pyr.clear();
            prev_pts.clear();
            alive_anchor_pts.clear();
            alive_anchor_cells.clear();
            anchor_active_cells = 0;

            if (gray.empty() || gray.cols < 16 || gray.rows < 16)
            {
                initial_track_count = 0;
                return;
            }

            const int w = gray.cols;
            const int h = gray.rows;
            unsigned int active_mask = 0U;

            for (int r = 0; r < kGridRows; ++r)
            {
                const int y0 = (r * h) / kGridRows;
                const int y1 = ((r + 1) * h) / kGridRows;
                for (int c = 0; c < kGridCols; ++c)
                {
                    const int x0 = (c * w) / kGridCols;
                    const int x1 = ((c + 1) * w) / kGridCols;
                    const int cw = x1 - x0;
                    const int ch = y1 - y0;
                    if (cw < 8 || ch < 8)
                        continue;

                    const cv::Mat roi = gray(cv::Rect(x0, y0, cw, ch));
                    std::vector<cv::Point2f> cell_pts;
                    const double min_dist = std::max(5.0, 0.12 * static_cast<double>(std::min(cw, ch)));
                    cv::goodFeaturesToTrack(
                        roi, cell_pts, kMaxCornersPerCell, 0.01, min_dist,
                        cv::noArray(), 3, false, 0.04);

                    if (!cell_pts.empty())
                    {
                        const int cell_id = r * kGridCols + c;
                        active_mask |= (1U << static_cast<unsigned int>(cell_id));
                        for (const auto &p : cell_pts)
                        {
                            cv::Point2f gp(p.x + static_cast<float>(x0), p.y + static_cast<float>(y0));
                            prev_pts.push_back(gp);
                            alive_anchor_pts.push_back(gp);
                            alive_anchor_cells.push_back(cell_id);
                        }
                    }
                }
            }

            if (prev_pts.size() < 24U)
            {
                std::vector<cv::Point2f> global_pts;
                cv::goodFeaturesToTrack(
                    gray, global_pts, 200, 0.002, 5.0,
                    cv::noArray(), 3, false, 0.04);
                prev_pts.clear();
                alive_anchor_pts.clear();
                alive_anchor_cells.clear();
                active_mask = 0U;
                for (const auto &gp : global_pts)
                {
                    const int c = std::clamp(static_cast<int>(gp.x * kGridCols / std::max(1, w)), 0, kGridCols - 1);
                    const int r = std::clamp(static_cast<int>(gp.y * kGridRows / std::max(1, h)), 0, kGridRows - 1);
                    const int cell_id = r * kGridCols + c;
                    active_mask |= (1U << static_cast<unsigned int>(cell_id));
                    prev_pts.push_back(gp);
                    alive_anchor_pts.push_back(gp);
                    alive_anchor_cells.push_back(cell_id);
                }
            }

            initial_track_count = static_cast<int>(prev_pts.size());
            anchor_active_cells = PopCount16(active_mask);
            if (!prev_pts.empty())
                cv::buildOpticalFlowPyramid(prev_gray, prev_pyr, cv::Size(kLkWinSize, kLkWinSize), kLkMaxLevel, true);
            prof_seed_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - _st0).count();
        }

        TrackMetrics TrackAgainstAnchor(const cv::Mat &cur_gray,
                                        double scale_to_output,
                                        int frames_since,
                                        int longest_edge)
        {
            TrackMetrics m;
            m.surviving = 0;
            m.overlap_ratio = 0.0;
            m.grid_coverage = 0.0;
            m.parallax_px = 0.0;
            m.total_flow_px = 0.0;
            m.tracking_ok = false;

            if (prev_gray.empty() || cur_gray.empty() ||
                prev_gray.size() != cur_gray.size() || prev_pts.size() < 8U)
            {
                prev_gray = cur_gray.clone();
                prev_pyr.clear();
                prev_pts.clear();
                alive_anchor_pts.clear();
                alive_anchor_cells.clear();
                return m;
            }

            const auto _pt0 = std::chrono::steady_clock::now();
            if (prev_pyr.empty())
                cv::buildOpticalFlowPyramid(prev_gray, prev_pyr, cv::Size(kLkWinSize, kLkWinSize), kLkMaxLevel, true);

            std::vector<cv::Mat> cur_pyr;
            cv::buildOpticalFlowPyramid(cur_gray, cur_pyr, cv::Size(kLkWinSize, kLkWinSize), kLkMaxLevel, true);
            const auto _kt0 = std::chrono::steady_clock::now();
            prof_pyr_s += std::chrono::duration<double>(_kt0 - _pt0).count();

            std::vector<cv::Point2f> cur_pts;
            std::vector<unsigned char> status_fwd;
            std::vector<float> err_fwd;
            const cv::TermCriteria term(cv::TermCriteria::COUNT | cv::TermCriteria::EPS, kLkMaxIters, kLkEps);
            cv::calcOpticalFlowPyrLK(
                prev_pyr, cur_pyr, prev_pts, cur_pts, status_fwd, err_fwd,
                cv::Size(kLkWinSize, kLkWinSize), kLkMaxLevel, term);

            const float max_x = static_cast<float>(cur_gray.cols - 3);
            const float max_y = static_cast<float>(cur_gray.rows - 3);
            const double max_fb_sq = cfg.fb_error_px * cfg.fb_error_px;

            std::vector<cv::Point2f> fwd_cur_pts;
            std::vector<cv::Point2f> fwd_prev_pts;
            std::vector<std::size_t> fwd_indices;
            fwd_cur_pts.reserve(prev_pts.size());
            fwd_prev_pts.reserve(prev_pts.size());
            fwd_indices.reserve(prev_pts.size());
            for (std::size_t k = 0; k < prev_pts.size(); ++k)
            {
                if (!status_fwd[k])
                    continue;
                const cv::Point2f &cp = cur_pts[k];
                if (!std::isfinite(cp.x) || !std::isfinite(cp.y) ||
                    cp.x < 2.0f || cp.x > max_x || cp.y < 2.0f || cp.y > max_y)
                {
                    continue;
                }
                fwd_cur_pts.push_back(cp);
                fwd_prev_pts.push_back(prev_pts[k]);
                fwd_indices.push_back(k);
            }

            std::vector<cv::Point2f> back_pts;
            std::vector<unsigned char> status_bwd;
            std::vector<float> err_bwd;
            if (!fwd_cur_pts.empty())
            {
                cv::calcOpticalFlowPyrLK(
                    cur_pyr, prev_pyr, fwd_cur_pts, back_pts, status_bwd, err_bwd,
                    cv::Size(kLkWinSize, kLkWinSize), kLkMaxLevel, term);
            }
            prof_klt_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - _kt0).count();

            std::vector<cv::Point2f> next_pts;
            std::vector<cv::Point2f> next_anchor_pts;
            std::vector<int> next_anchor_cells;
            next_pts.reserve(fwd_indices.size());
            next_anchor_pts.reserve(fwd_indices.size());
            next_anchor_cells.reserve(fwd_indices.size());

            unsigned int anchor_cell_mask = 0U;
            unsigned int cur_cell_mask = 0U;
            std::vector<double> flows_out;
            flows_out.reserve(fwd_indices.size());

            for (std::size_t j = 0; j < fwd_indices.size(); ++j)
            {
                if (!status_bwd[j])
                    continue;
                const std::size_t k = fwd_indices[j];
                const cv::Point2f &cp = fwd_cur_pts[j];
                const double fdx = static_cast<double>(fwd_prev_pts[j].x - back_pts[j].x);
                const double fdy = static_cast<double>(fwd_prev_pts[j].y - back_pts[j].y);
                if (fdx * fdx + fdy * fdy > max_fb_sq)
                    continue;

                next_pts.push_back(cp);
                next_anchor_pts.push_back(alive_anchor_pts[k]);
                next_anchor_cells.push_back(alive_anchor_cells[k]);

                anchor_cell_mask |= (1U << static_cast<unsigned int>(alive_anchor_cells[k]));
                const int cc = std::clamp(static_cast<int>(cp.x * kGridCols / std::max(1, cur_gray.cols)), 0, kGridCols - 1);
                const int cr = std::clamp(static_cast<int>(cp.y * kGridRows / std::max(1, cur_gray.rows)), 0, kGridRows - 1);
                cur_cell_mask |= (1U << static_cast<unsigned int>(cr * kGridCols + cc));

                const double dx = static_cast<double>(cp.x - alive_anchor_pts[k].x);
                const double dy = static_cast<double>(cp.y - alive_anchor_pts[k].y);
                flows_out.push_back(std::hypot(dx, dy) * scale_to_output);
            }

            prev_gray = cur_gray.clone();
            prev_pyr = std::move(cur_pyr);
            prev_pts = std::move(next_pts);
            alive_anchor_pts = std::move(next_anchor_pts);
            alive_anchor_cells = std::move(next_anchor_cells);

            m.surviving = static_cast<int>(prev_pts.size());
            m.overlap_ratio = (initial_track_count > 0)
                ? std::clamp(static_cast<double>(m.surviving) / static_cast<double>(initial_track_count), 0.0, 1.0)
                : 0.0;
            const int denom_cells = std::max(1, anchor_active_cells);
            const double anchor_cov = static_cast<double>(PopCount16(anchor_cell_mask)) / static_cast<double>(denom_cells);
            const double cur_cov = static_cast<double>(PopCount16(cur_cell_mask)) / static_cast<double>(denom_cells);
            m.grid_coverage = std::clamp(std::min(anchor_cov, cur_cov), 0.0, 1.0);
            m.total_flow_px = Quantile(flows_out, 0.50);
            const double flow_p75 = Quantile(flows_out, 0.75);

            const double eff_min_par = EffectiveMinParallaxPx(longest_edge);
            if (m.surviving >= 8 &&
                (frames_since >= cfg.min_frame_gap || in_sharpness_window) &&
                flow_p75 >= 0.5 * eff_min_par)
            {
                const auto _rt0 = std::chrono::steady_clock::now();
                ++prof_ransac_calls;
                cv::Mat inlier_mask;
                cv::Mat H = cv::findHomography(
                    alive_anchor_pts, prev_pts, cv::USAC_FAST,
                    cfg.homography_ransac_px, inlier_mask, 150, 0.995);
                prof_ransac_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - _rt0).count();
                if (!H.empty() && H.rows == 3 && H.cols == 3)
                {
                    cv::Mat H64;
                    H.convertTo(H64, CV_64F);
                    const double h00 = H64.at<double>(0, 0), h01 = H64.at<double>(0, 1), h02 = H64.at<double>(0, 2);
                    const double h10 = H64.at<double>(1, 0), h11 = H64.at<double>(1, 1), h12 = H64.at<double>(1, 2);
                    const double h20 = H64.at<double>(2, 0), h21 = H64.at<double>(2, 1), h22 = H64.at<double>(2, 2);

                    std::vector<double> resid_out;
                    resid_out.reserve(prev_pts.size());
                    for (std::size_t k = 0; k < prev_pts.size(); ++k)
                    {
                        const double ax = static_cast<double>(alive_anchor_pts[k].x);
                        const double ay = static_cast<double>(alive_anchor_pts[k].y);
                        const double w_den = h20 * ax + h21 * ay + h22;
                        if (std::abs(w_den) < 1e-6)
                            continue;
                        const double px = (h00 * ax + h01 * ay + h02) / w_den;
                        const double py = (h10 * ax + h11 * ay + h12) / w_den;
                        const double rx = static_cast<double>(prev_pts[k].x) - px;
                        const double ry = static_cast<double>(prev_pts[k].y) - py;
                        const double err_px = std::hypot(rx, ry) * scale_to_output;
                        if (std::isfinite(err_px))
                            resid_out.push_back(err_px);
                    }
                    if (!resid_out.empty())
                    {
                        const double p75 = Quantile(resid_out, 0.75);
                        m.parallax_px = std::min(p75, flow_p75);
                    }
                }
            }
            else
            {
                ++prof_ransac_skipped;
            }

            const int min_tracks = std::min(20, std::max(8, initial_track_count / 5));
            m.tracking_ok = (m.surviving >= min_tracks);
            return m;
        }

        std::string ClassifyMotion(const TrackMetrics &m,
                                   int longest_edge,
                                   const std::string &fallback_reason) const
        {
            const double min_par = EffectiveMinParallaxPx(longest_edge);
            const double rot_flow = EffectiveRotationFlowPx(longest_edge);
            if (m.parallax_px >= min_par)
                return "translation";
            if (fallback_reason == "translation" && m.parallax_px >= 0.7 * min_par)
                return "translation";
            if (m.parallax_px < 0.7 * min_par && m.total_flow_px >= 0.5 * rot_flow)
                return "rotation_bridge";
            if (!fallback_reason.empty())
                return fallback_reason;
            return "safety_anchor";
        }

        void EmitAndAnchor(BufferedFrame &&chosen,
                           const std::string &motion_type,
                           std::vector<SmartEmittedFrame> &out_emitted)
        {
            const double out_sharp = (cfg.min_sharpness_laplacian > 0.0)
                ? GetFullSharpness(chosen)
                : chosen.sharpness_analysis;

            SmartEmittedFrame out;
            out.raw_idx = chosen.raw_idx;
            out.t_s = chosen.t_s;
            out.exposure_s = chosen.exposure_s;
            out.zoom = chosen.zoom;
            out.width = chosen.width;
            out.height = chosen.height;
            out.sharpness_laplacian = std::round(out_sharp * 100.0) / 100.0;
            out.parallax_px = std::round(chosen.metrics.parallax_px * 100.0) / 100.0;
            out.overlap_ratio = std::round(chosen.metrics.overlap_ratio * 10000.0) / 10000.0;
            out.motion_type = motion_type;
            if (chosen.bgra && !chosen.bgra->empty())
            {
                if (chosen.bgra.use_count() == 1)
                    out.bgra = std::move(*chosen.bgra);
                else
                    out.bgra = *chosen.bgra;
            }
            else if (chosen.raw && !chosen.raw->empty())
            {
                if (chosen.prefer_raw_emit)
                {
                    if (chosen.raw.use_count() == 1)
                        out.raw_frame = std::move(*chosen.raw);
                    else
                        out.raw_frame = *chosen.raw;
                    out.has_raw_frame = true;
                }
                else
                {
                    int mw = 0, mh = 0;
                    MaterializeRawFrameToUprightBGRA(
                        *chosen.raw, 0, out.bgra, mw, mh);
                    if (out.width > 0 && out.height > 0 && (mw != out.width || mh != out.height))
                        ResizeBGRAIfNeeded(out.bgra, mw, mh, std::max(out.width, out.height));
                    out.width = mw;
                    out.height = mh;
                }
            }
            out_emitted.push_back(std::move(out));

            has_anchor = true;
            anchor_raw_idx = chosen.raw_idx;
            anchor_t_s = chosen.t_s;
            anchor_out_longest = std::max(chosen.width, chosen.height);
            SeedAnchorFeatures(chosen.ana_gray);

            in_sharpness_window = false;
            window_trigger_reason = "safety_anchor";
            window_candidates.clear();
            recent_safe_ring.clear();
            last_safe_frame.reset();
        }

        std::size_t PickSharpestIndex(std::vector<BufferedFrame> &cands) const
        {
            std::size_t best_pass = cands.size();
            std::size_t best_any = 0;
            for (std::size_t i = 0; i < cands.size(); ++i)
            {
                if (cands[i].sharpness_analysis > cands[best_any].sharpness_analysis)
                    best_any = i;
                if (PassesMinSharpness(cands[i]))
                {
                    if (best_pass == cands.size() ||
                        cands[i].sharpness_analysis > cands[best_pass].sharpness_analysis)
                    {
                        best_pass = i;
                    }
                }
            }
            return (best_pass < cands.size()) ? best_pass : best_any;
        }

        void PushSafeHistory(const BufferedFrame &bf)
        {
            last_safe_frame = bf;
            recent_safe_ring.push_back(bf);
            const std::size_t max_ring = static_cast<std::size_t>(std::max(2, cfg.sharpness_window_frames));
            while (recent_safe_ring.size() > max_ring)
                recent_safe_ring.pop_front();
        }

        void PrependTailToWorklist(std::vector<BufferedFrame> &tail,
                                   std::deque<BufferedFrame> &worklist) const
        {
            for (auto it = tail.rbegin(); it != tail.rend(); ++it)
            {
                worklist.push_front(std::move(*it));
            }
        }

        void ProcessWorklist(std::deque<BufferedFrame> &worklist,
                             std::vector<SmartEmittedFrame> &out_emitted,
                             int incoming_raw_idx = -1,
                             const std::function<RawFrameBuffer()> &capture_raw = {})
        {
            auto ensure_raw = [&](BufferedFrame &frame) {
                if (!frame.raw && (!frame.bgra || frame.bgra->empty()) &&
                    capture_raw && frame.raw_idx == incoming_raw_idx)
                {
                    const auto _ct0 = std::chrono::steady_clock::now();
                    ++prof_cap_calls;
                    RawFrameBuffer captured = capture_raw();
                    prof_cap_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - _ct0).count();
                    if (!captured.empty())
                        frame.raw = std::make_shared<RawFrameBuffer>(std::move(captured));
                }
            };

            const std::size_t max_steps = std::max<std::size_t>(
                64U, worklist.size() * static_cast<std::size_t>(std::max(4, cfg.sharpness_window_frames + 2)));
            std::size_t steps = 0;

            while (!worklist.empty() && steps < max_steps)
            {
                ++steps;
                BufferedFrame bf = std::move(worklist.front());
                worklist.pop_front();

                if (!has_anchor)
                {
                    bf.metrics = TrackMetrics{};
                    bf.metrics.overlap_ratio = 1.0;
                    bf.metrics.parallax_px = 0.0;
                    bf.is_safe = true;
                    ensure_raw(bf);
                    if (!PassesMinSharpness(bf))
                    {
                        if (!best_initial_fallback.has_value() ||
                            bf.sharpness_analysis > best_initial_fallback->sharpness_analysis)
                        {
                            best_initial_fallback = std::move(bf);
                        }
                        continue;
                    }
                    EmitAndAnchor(std::move(bf), "safety_anchor", out_emitted);
                    continue;
                }

                const int longest = std::max(bf.width, bf.height);
                const int frames_since = bf.raw_idx - anchor_raw_idx;
                bf.metrics = TrackAgainstAnchor(bf.ana_gray, bf.scale_to_output, frames_since, longest);
                bf.is_safe = bf.metrics.tracking_ok &&
                             bf.metrics.overlap_ratio >= cfg.min_overlap_ratio &&
                             bf.metrics.grid_coverage >= cfg.min_grid_coverage;

                const double min_par = EffectiveMinParallaxPx(longest);
                const double rot_flow = EffectiveRotationFlowPx(longest);
                const double dt = bf.t_s - anchor_t_s;

                if (!bf.is_safe)
                {
                    ensure_raw(bf);
                    // Backtrack guard: emit sharpest recent safe frame to prevent track break.
                    std::vector<BufferedFrame> pool;
                    std::string fallback_reason = "safety_anchor";
                    if (in_sharpness_window && !window_candidates.empty())
                    {
                        pool = std::move(window_candidates);
                        fallback_reason = window_trigger_reason;
                    }
                    else if (!recent_safe_ring.empty())
                    {
                        pool.assign(
                            std::make_move_iterator(recent_safe_ring.begin()),
                            std::make_move_iterator(recent_safe_ring.end()));
                        recent_safe_ring.clear();
                    }
                    else if (last_safe_frame.has_value())
                    {
                        pool.push_back(std::move(*last_safe_frame));
                        last_safe_frame.reset();
                    }

                    if (!pool.empty())
                    {
                        const std::size_t best_i = PickSharpestIndex(pool);
                        BufferedFrame chosen = std::move(pool[best_i]);
                        const std::string mt = ClassifyMotion(chosen.metrics, longest, fallback_reason);
                        std::vector<BufferedFrame> tail;
                        for (std::size_t k = best_i + 1; k < pool.size(); ++k)
                            tail.push_back(std::move(pool[k]));
                        tail.push_back(std::move(bf));
                        EmitAndAnchor(std::move(chosen), mt, out_emitted);
                        PrependTailToWorklist(tail, worklist);
                    }
                    else
                    {
                        const std::string mt = ClassifyMotion(bf.metrics, longest, "safety_anchor");
                        EmitAndAnchor(std::move(bf), mt, out_emitted);
                    }
                    continue;
                }

                // Frame is safe relative to current anchor
                ensure_raw(bf);
                PushSafeHistory(bf);

                if (in_sharpness_window)
                {
                    window_candidates.push_back(std::move(bf));
                    if (static_cast<int>(window_candidates.size()) >= std::max(1, cfg.sharpness_window_frames))
                    {
                        std::vector<BufferedFrame> pool = std::move(window_candidates);
                        const std::string reason = window_trigger_reason;
                        const std::size_t best_i = PickSharpestIndex(pool);
                        BufferedFrame chosen = std::move(pool[best_i]);
                        const std::string mt = ClassifyMotion(chosen.metrics, longest, reason);
                        std::vector<BufferedFrame> tail;
                        for (std::size_t k = best_i + 1; k < pool.size(); ++k)
                            tail.push_back(std::move(pool[k]));
                        EmitAndAnchor(std::move(chosen), mt, out_emitted);
                        PrependTailToWorklist(tail, worklist);
                    }
                    continue;
                }

                if (frames_since >= cfg.min_frame_gap)
                {
                    const bool trig_trans = (bf.metrics.parallax_px >= min_par);
                    const bool trig_rot = (bf.metrics.total_flow_px >= rot_flow);
                    const bool has_slow_motion = (bf.metrics.total_flow_px >= 0.004 * static_cast<double>(longest));
                    const bool trig_safety = has_slow_motion &&
                                             (dt >= cfg.max_time_gap_s || frames_since >= cfg.max_frame_gap);

                    if (trig_trans || trig_rot || trig_safety)
                    {
                        in_sharpness_window = true;
                        window_trigger_reason = trig_trans ? "translation"
                                                           : (trig_rot ? "rotation_bridge" : "safety_anchor");
                        window_candidates.clear();
                        window_candidates.push_back(std::move(bf));
                        if (cfg.sharpness_window_frames <= 1)
                        {
                            BufferedFrame chosen = std::move(window_candidates.front());
                            const std::string mt = ClassifyMotion(chosen.metrics, longest, window_trigger_reason);
                            EmitAndAnchor(std::move(chosen), mt, out_emitted);
                        }
                    }
                }
            }
        }

        void PushFrame(SmartCandidateFrame &&cand,
                       std::vector<SmartEmittedFrame> &out_emitted)
        {
            if (cand.bgra.empty() || cand.width <= 0 || cand.height <= 0)
                return;

            BufferedFrame bf;
            BuildAnalysisGray(
                cand.bgra.data(), cand.width, cand.height,
                cfg.analysis_max_edge, bf.ana_gray, bf.scale_to_output);
            bf.sharpness_analysis = ComputeLaplacianVarianceGray(bf.ana_gray);
            bf.raw_idx = cand.raw_idx;
            bf.t_s = cand.t_s;
            bf.exposure_s = cand.exposure_s;
            bf.zoom = cand.zoom;
            bf.width = cand.width;
            bf.height = cand.height;
            bf.bgra = std::make_shared<std::vector<unsigned char>>(std::move(cand.bgra));

            std::deque<BufferedFrame> worklist;
            worklist.push_back(std::move(bf));
            ProcessWorklist(worklist, out_emitted);
        }

        void PushFrameWithGray(const SmartCandidateInfo &info,
                               const unsigned char *gray,
                               int gray_w,
                               int gray_h,
                               int gray_stride,
                               const std::function<RawFrameBuffer()> &capture_raw,
                               std::vector<SmartEmittedFrame> &out_emitted)
        {
            if (!gray || gray_w <= 0 || gray_h <= 0 || gray_stride < gray_w ||
                info.width <= 0 || info.height <= 0)
            {
                return;
            }

            const cv::Mat gray_view(
                gray_h, gray_w, CV_8UC1,
                const_cast<unsigned char *>(gray),
                static_cast<std::size_t>(gray_stride));

            BufferedFrame bf;
            bf.ana_gray = gray_view.clone();
            bf.scale_to_output = (info.scale_to_output > 0.0)
                ? info.scale_to_output
                : (static_cast<double>(std::max(info.width, info.height)) /
                   static_cast<double>(std::max(gray_w, gray_h)));
            const auto _lt0 = std::chrono::steady_clock::now();
            bf.sharpness_analysis = ComputeLaplacianVarianceGray(bf.ana_gray);
            prof_lap_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - _lt0).count();
            ++prof_frames;
            bf.raw_idx = info.raw_idx;
            bf.t_s = info.t_s;
            bf.exposure_s = info.exposure_s;
            bf.zoom = info.zoom;
            bf.width = info.width;
            bf.height = info.height;
            bf.prefer_raw_emit = true;

            std::deque<BufferedFrame> worklist;
            worklist.push_back(std::move(bf));
            ProcessWorklist(worklist, out_emitted, info.raw_idx, capture_raw);
        }

        bool ShouldPreferFullRate() const
        {
            if (!has_anchor || in_sharpness_window || !last_safe_frame.has_value())
                return true;
            const auto &m = last_safe_frame->metrics;
            if (!m.tracking_ok)
                return true;
            if (m.overlap_ratio < cfg.min_overlap_ratio + 0.10)
                return true;
            if (m.grid_coverage < cfg.min_grid_coverage + 0.10)
                return true;
            const int longest = std::max(1, anchor_out_longest);
            if (m.parallax_px >= 0.7 * EffectiveMinParallaxPx(longest))
                return true;
            if (m.total_flow_px >= 0.7 * EffectiveRotationFlowPx(longest))
                return true;
            return false;
        }

        void Finish(std::vector<SmartEmittedFrame> &out_emitted)
        {
            const auto _print_prof = [&]() {
                if (std::getenv("POSDK_VIDEO_PROFILE"))
                {
                    std::fprintf(stderr,
                                 "[SelectorProfile] frames=%d seeds=%d cap_calls=%d ransac_calls=%d ransac_skipped=%d "
                                 "lap_s=%.3f seed_s=%.3f pyr_s=%.3f klt_s=%.3f ransac_s=%.3f cap_s=%.3f\n",
                                 prof_frames, prof_seeds, prof_cap_calls, prof_ransac_calls, prof_ransac_skipped,
                                 prof_lap_s, prof_seed_s, prof_pyr_s, prof_klt_s, prof_ransac_s, prof_cap_s);
                }
            };
            if (!has_anchor)
            {
                if (best_initial_fallback.has_value())
                {
                    EmitAndAnchor(std::move(*best_initial_fallback), "safety_anchor", out_emitted);
                    best_initial_fallback.reset();
                }
                _print_prof();
                return;
            }

            if (in_sharpness_window && !window_candidates.empty())
            {
                std::vector<BufferedFrame> pool = std::move(window_candidates);
                const std::string reason = window_trigger_reason;
                const std::size_t best_i = PickSharpestIndex(pool);
                BufferedFrame chosen = std::move(pool[best_i]);
                const int longest = std::max(chosen.width, chosen.height);
                const std::string mt = ClassifyMotion(chosen.metrics, longest, reason);
                std::vector<BufferedFrame> tail;
                for (std::size_t k = best_i + 1; k < pool.size(); ++k)
                    tail.push_back(std::move(pool[k]));
                EmitAndAnchor(std::move(chosen), mt, out_emitted);
                if (!tail.empty())
                {
                    std::deque<BufferedFrame> worklist;
                    PrependTailToWorklist(tail, worklist);
                    ProcessWorklist(worklist, out_emitted);
                    // Flush any newly opened sharpness window from tail replay
                    if (in_sharpness_window && !window_candidates.empty())
                    {
                        std::vector<BufferedFrame> tail_pool = std::move(window_candidates);
                        const std::string tail_reason = window_trigger_reason;
                        const std::size_t tb = PickSharpestIndex(tail_pool);
                        BufferedFrame tchosen = std::move(tail_pool[tb]);
                        const int tlongest = std::max(tchosen.width, tchosen.height);
                        const std::string tmt = ClassifyMotion(tchosen.metrics, tlongest, tail_reason);
                        EmitAndAnchor(std::move(tchosen), tmt, out_emitted);
                        _print_prof();
                        return;
                    }
                }
                else
                {
                    _print_prof();
                    return;
                }
            }

            if (last_safe_frame.has_value())
            {
                const int longest = std::max(last_safe_frame->width, last_safe_frame->height);
                const double min_par = EffectiveMinParallaxPx(longest);
                const double rot_flow = EffectiveRotationFlowPx(longest);
                const auto &m = last_safe_frame->metrics;
                const bool moved_enough =
                    (m.parallax_px >= 0.5 * min_par) ||
                    (m.total_flow_px >= 0.35 * rot_flow) ||
                    (m.overlap_ratio < 0.85);
                if (moved_enough)
                {
                    if (!recent_safe_ring.empty())
                    {
                        std::vector<BufferedFrame> pool(
                            std::make_move_iterator(recent_safe_ring.begin()),
                            std::make_move_iterator(recent_safe_ring.end()));
                        recent_safe_ring.clear();
                        const std::size_t best_i = PickSharpestIndex(pool);
                        BufferedFrame chosen = std::move(pool[best_i]);
                        const std::string mt = ClassifyMotion(chosen.metrics, longest, "safety_anchor");
                        EmitAndAnchor(std::move(chosen), mt, out_emitted);
                    }
                    else
                    {
                        BufferedFrame chosen = std::move(*last_safe_frame);
                        const std::string mt = ClassifyMotion(chosen.metrics, longest, "safety_anchor");
                        EmitAndAnchor(std::move(chosen), mt, out_emitted);
                    }
                }
            }
            _print_prof();
        }
    };

    SmartKeyframeConfig SmartKeyframeSelector::ResolveConfig(const VideoExtractOptions &options)
    {
        SmartKeyframeConfig cfg;
        const std::string preset = LowerAsciiCopy(options.keyframe_preset);
        if (preset == "dense")
        {
            cfg.min_parallax_frac = 0.018;
            cfg.rotation_flow_frac = 0.065;
            cfg.min_overlap_ratio = 0.65;
            cfg.min_grid_coverage = 0.50;
            cfg.max_time_gap_s = 1.0;
            cfg.max_frame_gap = 45;
            cfg.min_frame_gap = 2;
            cfg.sharpness_window_frames = 5;
        }
        else if (preset == "compact")
        {
            cfg.min_parallax_frac = 0.048;
            cfg.rotation_flow_frac = 0.140;
            cfg.min_overlap_ratio = 0.40;
            cfg.min_grid_coverage = 0.34;
            cfg.max_time_gap_s = 2.5;
            cfg.max_frame_gap = 120;
            cfg.min_frame_gap = 5;
            cfg.sharpness_window_frames = 7;
        }
        else
        {
            // balanced (default)
            cfg.min_parallax_frac = 0.030;
            cfg.rotation_flow_frac = 0.100;
            cfg.min_overlap_ratio = 0.52;
            cfg.min_grid_coverage = 0.42;
            cfg.max_time_gap_s = 1.5;
            cfg.max_frame_gap = 75;
            cfg.min_frame_gap = 3;
            cfg.sharpness_window_frames = 5;
        }

        if (options.kf_min_parallax_px > 0.0)
            cfg.min_parallax_px_override = options.kf_min_parallax_px;
        if (options.kf_min_overlap_ratio > 0.0 && options.kf_min_overlap_ratio < 1.0)
            cfg.min_overlap_ratio = options.kf_min_overlap_ratio;
        if (options.kf_max_time_gap_sec > 0.0)
            cfg.max_time_gap_s = options.kf_max_time_gap_sec;
        if (options.kf_sharpness_window > 0)
            cfg.sharpness_window_frames = std::clamp(options.kf_sharpness_window, 1, 30);

        cfg.min_sharpness_laplacian = std::max(0.0, options.min_sharpness_laplacian);
        return cfg;
    }

    SmartKeyframeSelector::SmartKeyframeSelector(const VideoExtractOptions &options)
        : impl_(std::make_unique<Impl>(options))
    {
    }

    SmartKeyframeSelector::~SmartKeyframeSelector() = default;

    void SmartKeyframeSelector::PushFrame(SmartCandidateFrame &&frame,
                                          std::vector<SmartEmittedFrame> &out_emitted)
    {
        impl_->PushFrame(std::move(frame), out_emitted);
    }

    void SmartKeyframeSelector::PushFrameWithGray(
        const SmartCandidateInfo &info,
        const unsigned char *gray,
        int gray_w,
        int gray_h,
        int gray_stride,
        const std::function<RawFrameBuffer()> &capture_raw,
        std::vector<SmartEmittedFrame> &out_emitted)
    {
        impl_->PushFrameWithGray(info, gray, gray_w, gray_h, gray_stride, capture_raw, out_emitted);
    }

    bool SmartKeyframeSelector::ShouldPreferFullRate() const
    {
        return impl_->ShouldPreferFullRate();
    }

    void SmartKeyframeSelector::Finish(std::vector<SmartEmittedFrame> &out_emitted)
    {
        impl_->Finish(out_emitted);
    }

} // namespace PoSDK::video_extractor
