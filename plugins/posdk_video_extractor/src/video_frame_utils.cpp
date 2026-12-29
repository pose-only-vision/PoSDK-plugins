#include "video_frame_utils.hpp"

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#ifdef __APPLE__
#include <Accelerate/Accelerate.h>
#endif

namespace PoSDK::video_extractor
{
    namespace
    {
        int NormalizeQuarterTurnDeg(int rotation_cw_deg)
        {
            const int norm = ((rotation_cw_deg % 360) + 360) % 360;
            if (norm == 90 || norm == 180 || norm == 270)
                return norm;
            return 0;
        }

        double LaplacianVarianceFromGray(const cv::Mat &gray)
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
            const double n = static_cast<double>(static_cast<std::int64_t>(rows) * static_cast<std::int64_t>(cols));
            const double mean = static_cast<double>(sum) / n;
            const double var = static_cast<double>(sq_sum) / n - mean * mean;
            return var > 0.0 ? var : 0.0;
        }

        void ConvertNV12MatrixExactToBGRA(
            const unsigned char *y_plane,
            int y_stride,
            const unsigned char *uv_plane,
            int uv_stride,
            int raw_w,
            int raw_h,
            bool is_full_range,
            bool is_bt601,
            cv::Mat &out_bgra)
        {
            // Fixed-point ITU-R BT.601 / BT.709 conversion (12-bit fractional precision).
            constexpr int kShift = 12;
            constexpr int kScale = 1 << kShift;
            constexpr int kHalf = 1 << (kShift - 1);

            const double y_off = is_full_range ? 0.0 : 16.0;
            const double c_y = is_full_range ? 1.0 : (255.0 / 219.0);
            const double c_uv = is_full_range ? 1.0 : (255.0 / 224.0);

            const double r_cr = (is_bt601 ? 1.402000 : 1.574800) * c_uv;
            const double g_cb = (is_bt601 ? -0.344136 : -0.187324) * c_uv;
            const double g_cr = (is_bt601 ? -0.714136 : -0.468124) * c_uv;
            const double b_cb = (is_bt601 ? 1.772000 : 1.855600) * c_uv;

            const int cy_q = static_cast<int>(std::llround(c_y * kScale));
            const int r_cr_q = static_cast<int>(std::llround(r_cr * kScale));
            const int g_cb_q = static_cast<int>(std::llround(g_cb * kScale));
            const int g_cr_q = static_cast<int>(std::llround(g_cr * kScale));
            const int b_cb_q = static_cast<int>(std::llround(b_cb * kScale));
            const int y_off_i = static_cast<int>(y_off);

            out_bgra.create(raw_h, raw_w, CV_8UC4);
            for (int y = 0; y < raw_h; ++y)
            {
                const unsigned char *y_row = y_plane + static_cast<std::size_t>(y) * static_cast<std::size_t>(y_stride);
                const unsigned char *uv_row = uv_plane + static_cast<std::size_t>(y >> 1) * static_cast<std::size_t>(uv_stride);
                unsigned char *dst_row = out_bgra.ptr<unsigned char>(y);
                for (int x = 0; x < raw_w; ++x)
                {
                    const int ys = (static_cast<int>(y_row[x]) - y_off_i) * cy_q + kHalf;
                    const int uv_idx = (x >> 1) * 2;
                    const int cb = static_cast<int>(uv_row[uv_idx]) - 128;
                    const int cr = static_cast<int>(uv_row[uv_idx + 1]) - 128;
                    const int b = (ys + b_cb_q * cb) >> kShift;
                    const int g = (ys + g_cb_q * cb + g_cr_q * cr) >> kShift;
                    const int r = (ys + r_cr_q * cr) >> kShift;
                    dst_row[x * 4 + 0] = static_cast<unsigned char>(std::clamp(b, 0, 255));
                    dst_row[x * 4 + 1] = static_cast<unsigned char>(std::clamp(g, 0, 255));
                    dst_row[x * 4 + 2] = static_cast<unsigned char>(std::clamp(r, 0, 255));
                    dst_row[x * 4 + 3] = 255;
                }
            }
        }
    } // namespace

    std::size_t ExpectedNV12ByteSize(int raw_w, int raw_h)
    {
        if (raw_w <= 0 || raw_h <= 0)
            return 0;
        const std::size_t y_bytes = static_cast<std::size_t>(raw_w) * static_cast<std::size_t>(raw_h);
        const std::size_t uv_w = static_cast<std::size_t>((raw_w + 1) / 2);
        const std::size_t uv_h = static_cast<std::size_t>((raw_h + 1) / 2);
        return y_bytes + uv_w * uv_h * 2U;
    }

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
        int &dst_h)
    {
        const int uv_w = (raw_w + 1) / 2;
        const int uv_h = (raw_h + 1) / 2;
        if (!y_plane || !uv_plane || raw_w <= 0 || raw_h <= 0 ||
            y_stride < raw_w || uv_stride < uv_w * 2)
        {
            dst_bgra.clear();
            dst_w = 0;
            dst_h = 0;
            return false;
        }

        cv::Mat unrotated_bgra;
        if (is_bt601 && !is_full_range)
        {
            if ((raw_w % 2) == 0 && (raw_h % 2) == 0)
            {
                const cv::Mat y_mat(
                    raw_h, raw_w, CV_8UC1,
                    const_cast<unsigned char *>(y_plane),
                    static_cast<std::size_t>(y_stride));
                const cv::Mat uv_mat(
                    uv_h, uv_w, CV_8UC2,
                    const_cast<unsigned char *>(uv_plane),
                    static_cast<std::size_t>(uv_stride));
                cv::cvtColorTwoPlane(y_mat, uv_mat, unrotated_bgra, cv::COLOR_YUV2BGRA_NV12);
            }
            else
            {
                const int even_w = uv_w * 2;
                const int even_h = uv_h * 2;
                cv::Mat y_even(even_h, even_w, CV_8UC1);
                for (int y = 0; y < even_h; ++y)
                {
                    const int sy = std::min(y, raw_h - 1);
                    const unsigned char *src = y_plane + static_cast<std::size_t>(sy) * static_cast<std::size_t>(y_stride);
                    unsigned char *dst = y_even.ptr<unsigned char>(y);
                    std::memcpy(dst, src, static_cast<std::size_t>(raw_w));
                    if (even_w > raw_w)
                        dst[raw_w] = src[raw_w - 1];
                }
                const cv::Mat uv_mat(
                    uv_h, uv_w, CV_8UC2,
                    const_cast<unsigned char *>(uv_plane),
                    static_cast<std::size_t>(uv_stride));
                cv::Mat bgra_even;
                cv::cvtColorTwoPlane(y_even, uv_mat, bgra_even, cv::COLOR_YUV2BGRA_NV12);
                unrotated_bgra = bgra_even(cv::Rect(0, 0, raw_w, raw_h));
            }
        }
        else
        {
            ConvertNV12MatrixExactToBGRA(
                y_plane, y_stride, uv_plane, uv_stride,
                raw_w, raw_h, is_full_range, is_bt601, unrotated_bgra);
        }

        const int norm_deg = NormalizeQuarterTurnDeg(rotation_cw_deg);
        cv::Mat out_mat;
        if (norm_deg == 90)
            cv::rotate(unrotated_bgra, out_mat, cv::ROTATE_90_CLOCKWISE);
        else if (norm_deg == 180)
            cv::rotate(unrotated_bgra, out_mat, cv::ROTATE_180);
        else if (norm_deg == 270)
            cv::rotate(unrotated_bgra, out_mat, cv::ROTATE_90_COUNTERCLOCKWISE);
        else
            out_mat = unrotated_bgra;

        if (!out_mat.isContinuous())
            out_mat = out_mat.clone();

        dst_w = out_mat.cols;
        dst_h = out_mat.rows;
        const std::size_t total_bytes =
            static_cast<std::size_t>(dst_w) * static_cast<std::size_t>(dst_h) * 4U;
        dst_bgra.resize(total_bytes);
        if (total_bytes > 0)
            std::memcpy(dst_bgra.data(), out_mat.data, total_bytes);
        return true;
    }

#ifdef __APPLE__
    namespace
    {
        const vImage_YpCbCrToARGB *GetCachedVImageInfo(bool is_full_range, bool is_bt601)
        {
            static std::once_flag once_flags[2][2];
            static vImage_YpCbCrToARGB infos[2][2];
            static bool ok[2][2] = {{false, false}, {false, false}};
            const int ri = is_full_range ? 1 : 0;
            const int mi = is_bt601 ? 1 : 0;
            std::call_once(once_flags[ri][mi], [ri, mi, is_full_range, is_bt601]() {
                vImage_YpCbCrPixelRange pixel_range = is_full_range
                    ? vImage_YpCbCrPixelRange{0, 128, 255, 255, 255, 1, 255, 1}
                    : vImage_YpCbCrPixelRange{16, 128, 235, 240, 235, 16, 240, 16};
                const vImage_YpCbCrToARGBMatrix *matrix = is_bt601
                    ? kvImage_YpCbCrToARGBMatrix_ITU_R_601_4
                    : kvImage_YpCbCrToARGBMatrix_ITU_R_709_2;
                const vImage_Error err = vImageConvert_YpCbCrToARGB_GenerateConversion(
                    matrix, &pixel_range, &infos[ri][mi],
                    kvImage420Yp8_CbCr8, kvImageARGB8888, kvImageNoFlags);
                ok[ri][mi] = (err == kvImageNoError);
            });
            return ok[ri][mi] ? &infos[ri][mi] : nullptr;
        }
    } // namespace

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
        int &dst_h)
    {
        const int uv_w = (raw_w + 1) / 2;
        const int uv_h = (raw_h + 1) / 2;
        if (!y_plane || !uv_plane || raw_w <= 0 || raw_h <= 0 ||
            y_stride < raw_w || uv_stride < uv_w * 2)
        {
            dst_bgra.clear();
            dst_w = 0;
            dst_h = 0;
            return false;
        }

        const vImage_YpCbCrToARGB *info = GetCachedVImageInfo(is_full_range, is_bt601);
        if (!info)
        {
            return ConvertNV12ToUprightBGRA(
                y_plane, y_stride, uv_plane, uv_stride,
                raw_w, raw_h, rotation_cw_deg, is_full_range, is_bt601,
                dst_bgra, dst_w, dst_h);
        }

        vImage_Buffer src_y;
        src_y.data = const_cast<unsigned char *>(y_plane);
        src_y.width = static_cast<vImagePixelCount>(raw_w);
        src_y.height = static_cast<vImagePixelCount>(raw_h);
        src_y.rowBytes = static_cast<size_t>(y_stride);

        vImage_Buffer src_uv;
        src_uv.data = const_cast<unsigned char *>(uv_plane);
        src_uv.width = static_cast<vImagePixelCount>(uv_w);
        src_uv.height = static_cast<vImagePixelCount>(uv_h);
        src_uv.rowBytes = static_cast<size_t>(uv_stride);

        // Permute ARGB -> BGRA byte order ({B=3, G=2, R=1, A=0}).
        const uint8_t permute_map[4] = {3, 2, 1, 0};
        const int norm_deg = NormalizeQuarterTurnDeg(rotation_cw_deg);
        const std::size_t raw_bytes =
            static_cast<std::size_t>(raw_w) * static_cast<std::size_t>(raw_h) * 4U;

        if (norm_deg == 0)
        {
            dst_bgra.resize(raw_bytes);
            vImage_Buffer dst_buf;
            dst_buf.data = dst_bgra.data();
            dst_buf.width = static_cast<vImagePixelCount>(raw_w);
            dst_buf.height = static_cast<vImagePixelCount>(raw_h);
            dst_buf.rowBytes = static_cast<size_t>(raw_w) * 4U;
            const vImage_Error err = vImageConvert_420Yp8_CbCr8ToARGB8888(
                &src_y, &src_uv, &dst_buf, info, permute_map, 255, kvImageNoFlags);
            if (err != kvImageNoError)
            {
                return ConvertNV12ToUprightBGRA(
                    y_plane, y_stride, uv_plane, uv_stride,
                    raw_w, raw_h, rotation_cw_deg, is_full_range, is_bt601,
                    dst_bgra, dst_w, dst_h);
            }
            dst_w = raw_w;
            dst_h = raw_h;
            return true;
        }

        std::vector<unsigned char> tmp_bgra(raw_bytes);
        vImage_Buffer tmp_buf;
        tmp_buf.data = tmp_bgra.data();
        tmp_buf.width = static_cast<vImagePixelCount>(raw_w);
        tmp_buf.height = static_cast<vImagePixelCount>(raw_h);
        tmp_buf.rowBytes = static_cast<size_t>(raw_w) * 4U;
        const vImage_Error conv_err = vImageConvert_420Yp8_CbCr8ToARGB8888(
            &src_y, &src_uv, &tmp_buf, info, permute_map, 255, kvImageNoFlags);
        if (conv_err != kvImageNoError)
        {
            return ConvertNV12ToUprightBGRA(
                y_plane, y_stride, uv_plane, uv_stride,
                raw_w, raw_h, rotation_cw_deg, is_full_range, is_bt601,
                dst_bgra, dst_w, dst_h);
        }

        const int out_w = (norm_deg == 90 || norm_deg == 270) ? raw_h : raw_w;
        const int out_h = (norm_deg == 90 || norm_deg == 270) ? raw_w : raw_h;
        dst_bgra.resize(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4U);
        vImage_Buffer dst_buf;
        dst_buf.data = dst_bgra.data();
        dst_buf.width = static_cast<vImagePixelCount>(out_w);
        dst_buf.height = static_cast<vImagePixelCount>(out_h);
        dst_buf.rowBytes = static_cast<size_t>(out_w) * 4U;

        // Apple vImageRotate90 constants are CCW: 0°->0, 90°CW->3, 180°->2, 270°CW->1.
        const uint8_t rot_const = (norm_deg == 90) ? 3 : ((norm_deg == 180) ? 2 : 1);
        const Pixel_8888 bg = {0, 0, 0, 255};
        const vImage_Error rot_err = vImageRotate90_ARGB8888(
            &tmp_buf, &dst_buf, rot_const, bg, kvImageNoFlags);
        if (rot_err != kvImageNoError)
        {
            return ConvertNV12ToUprightBGRA(
                y_plane, y_stride, uv_plane, uv_stride,
                raw_w, raw_h, rotation_cw_deg, is_full_range, is_bt601,
                dst_bgra, dst_w, dst_h);
        }
        dst_w = out_w;
        dst_h = out_h;
        return true;
    }
#endif

    bool MaterializeRawFrameToUprightBGRA(
        const RawFrameBuffer &raw,
        int max_edge,
        std::vector<unsigned char> &dst_bgra,
        int &dst_w,
        int &dst_h)
    {
        if (raw.empty())
        {
            dst_bgra.clear();
            dst_w = 0;
            dst_h = 0;
            return false;
        }
        if (raw.format == RawPixelFormat::NV12)
        {
            const std::size_t expected = ExpectedNV12ByteSize(raw.raw_w, raw.raw_h);
            if (raw.data.size() < expected)
            {
                dst_bgra.clear();
                dst_w = 0;
                dst_h = 0;
                return false;
            }
            const int y_stride = raw.raw_w;
            const int uv_stride = ((raw.raw_w + 1) / 2) * 2;
            const unsigned char *y_ptr = raw.data.data();
            const unsigned char *uv_ptr = y_ptr + static_cast<std::size_t>(raw.raw_w) * static_cast<std::size_t>(raw.raw_h);
#ifdef __APPLE__
            const bool ok = ConvertNV12ToUprightBGRAVImage(
                y_ptr, y_stride, uv_ptr, uv_stride,
                raw.raw_w, raw.raw_h, raw.rotation_cw_deg,
                raw.is_full_range, raw.is_bt601,
                dst_bgra, dst_w, dst_h);
#else
            const bool ok = ConvertNV12ToUprightBGRA(
                y_ptr, y_stride, uv_ptr, uv_stride,
                raw.raw_w, raw.raw_h, raw.rotation_cw_deg,
                raw.is_full_range, raw.is_bt601,
                dst_bgra, dst_w, dst_h);
#endif
            if (!ok)
                return false;
        }
        else
        {
            const std::size_t expected =
                static_cast<std::size_t>(raw.raw_w) * static_cast<std::size_t>(raw.raw_h) * 4U;
            if (raw.data.size() < expected)
            {
                dst_bgra.clear();
                dst_w = 0;
                dst_h = 0;
                return false;
            }
            ApplyOrthogonalTransformBGRA(
                raw.data.data(), raw.raw_w, raw.raw_h, raw.raw_w * 4,
                raw.rotation_cw_deg, dst_bgra, dst_w, dst_h);
        }
        ResizeBGRAIfNeeded(dst_bgra, dst_w, dst_h, max_edge);
        return !dst_bgra.empty();
    }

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
        return LaplacianVarianceFromGray(gray);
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
