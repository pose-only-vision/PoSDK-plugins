#include "video_frame_utils.hpp"

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace PoSDK::video_extractor
{

    void ApplyOrthogonalTransformBGRA(
        const unsigned char *src_bgra,
        int src_w,
        int src_h,
        int src_stride,
        int rotation_cw_deg,
        std::vector<unsigned char> &dst_bgra,
        int &dst_w,
        int &dst_h)
    {
        if (!src_bgra || src_w <= 0 || src_h <= 0 || src_stride < src_w * 4)
        {
            dst_bgra.clear();
            dst_w = 0;
            dst_h = 0;
            return;
        }

        const cv::Mat src_view(
            src_h, src_w, CV_8UC4,
            const_cast<unsigned char *>(src_bgra),
            static_cast<std::size_t>(src_stride));

        const int norm_deg = ((rotation_cw_deg % 360) + 360) % 360;
        cv::Mat out_mat;
        if (norm_deg == 90)
        {
            cv::rotate(src_view, out_mat, cv::ROTATE_90_CLOCKWISE);
        }
        else if (norm_deg == 180)
        {
            cv::rotate(src_view, out_mat, cv::ROTATE_180);
        }
        else if (norm_deg == 270)
        {
            cv::rotate(src_view, out_mat, cv::ROTATE_90_COUNTERCLOCKWISE);
        }
        else
        {
            out_mat = src_view.clone();
        }

        if (!out_mat.isContinuous())
            out_mat = out_mat.clone();

        dst_w = out_mat.cols;
        dst_h = out_mat.rows;
        const std::size_t total_bytes =
            static_cast<std::size_t>(dst_w) * static_cast<std::size_t>(dst_h) * 4U;
        dst_bgra.resize(total_bytes);
        if (total_bytes > 0)
            std::memcpy(dst_bgra.data(), out_mat.data, total_bytes);
    }

    void ResizeBGRAIfNeeded(
        std::vector<unsigned char> &bgra,
        int &w,
        int &h,
        int max_edge)
    {
        if (max_edge <= 0 || w <= 0 || h <= 0)
            return;
        const int longest = std::max(w, h);
        if (longest <= max_edge)
            return;

        const double scale = static_cast<double>(max_edge) / static_cast<double>(longest);
        const int new_w = std::max(1, static_cast<int>(std::llround(w * scale)));
        const int new_h = std::max(1, static_cast<int>(std::llround(h * scale)));

        const cv::Mat src(h, w, CV_8UC4, bgra.data());
        cv::Mat resized;
        cv::resize(src, resized, cv::Size(new_w, new_h), 0.0, 0.0, cv::INTER_AREA);
        if (!resized.isContinuous())
            resized = resized.clone();

        w = resized.cols;
        h = resized.rows;
        const std::size_t total_bytes =
            static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U;
        bgra.resize(total_bytes);
        if (total_bytes > 0)
            std::memcpy(bgra.data(), resized.data, total_bytes);
    }

    double ComputeLaplacianVarianceBGRA(
        const unsigned char *bgra,
        int w,
        int h,
        int stride_bytes)
    {
        if (!bgra || w < 3 || h < 3 || stride_bytes < w * 4)
            return 0.0;
        const cv::Mat src(
            h, w, CV_8UC4,
            const_cast<unsigned char *>(bgra),
            static_cast<std::size_t>(stride_bytes));
        cv::Mat gray;
        cv::cvtColor(src, gray, cv::COLOR_BGRA2GRAY);
        cv::Mat lap;
        cv::Laplacian(gray, lap, CV_64F);
        cv::Scalar mean, stddev;
        cv::meanStdDev(lap, mean, stddev);
        return stddev[0] * stddev[0];
    }

    bool WriteEncodedImageBGRA(
        const unsigned char *bgra,
        int w,
        int h,
        const std::string &output_path,
        const std::string &image_format,
        int jpeg_quality)
    {
        if (!bgra || w <= 0 || h <= 0 || output_path.empty())
            return false;
        const cv::Mat src(h, w, CV_8UC4, const_cast<unsigned char *>(bgra));
        cv::Mat bgr;
        cv::cvtColor(src, bgr, cv::COLOR_BGRA2BGR);
        std::vector<int> params;
        if (image_format == "jpg" || image_format == "jpeg")
        {
            params.push_back(cv::IMWRITE_JPEG_QUALITY);
            params.push_back(std::clamp(jpeg_quality, 1, 100));
        }
        return cv::imwrite(output_path, bgr, params);
    }

    double ComputeFocalLengthPxFromFov(double fov_deg, int width, int height)
    {
        if (fov_deg <= 0.0 || fov_deg >= 179.0 || width <= 0 || height <= 0)
            return 0.0;
        const double half_rad = 0.5 * fov_deg * 3.14159265358979323846 / 180.0;
        const double denom = std::tan(half_rad);
        if (denom <= 1e-9)
            return 0.0;
        return (0.5 * static_cast<double>(width)) / denom;
    }

    double ComputeFocalLengthPxFromF35(double f35_mm, int width, int height)
    {
        if (f35_mm <= 0.0 || width <= 0 || height <= 0)
            return 0.0;
        return (f35_mm / 36.0) * static_cast<double>(std::max(width, height));
    }

    double ComputeF35FromFov(double fov_deg, int width, int height)
    {
        const double fx = ComputeFocalLengthPxFromFov(fov_deg, width, height);
        const int longest = std::max(width, height);
        if (fx <= 0.0 || longest <= 0)
            return 26.0;
        return (fx / static_cast<double>(longest)) * 36.0;
    }

} // namespace PoSDK::video_extractor
