#include "avfoundation_video_extractor.hpp"
#include "smart_keyframe_selector.hpp"

#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace PoSDK::video_extractor
{
    namespace
    {
        struct LivePhotoSample
        {
            double pts_s = 0.0;
            double exposure_s = 0.02;
            double zoom = 1.0;
        };

        struct PendingCandidate
        {
            bool has_data = false;
            long long win_idx = -1;
            int raw_idx = 0;
            double t_s = 0.0;
            double sharpness = 0.0;
            double parallax_px = 0.0;
            double overlap_ratio = 1.0;
            std::string motion_type = "safety_anchor";
            double exposure_s = 0.02;
            double zoom = 1.0;
            int width = 0;
            int height = 0;
            std::vector<unsigned char> bgra;
            RawFrameBuffer raw_frame;
            bool has_raw_frame = false;
        };

        struct EncodeJob
        {
            std::vector<unsigned char> bgra;
            RawFrameBuffer raw_frame;
            bool has_raw_frame = false;
            int max_image_edge = 0;
            int width = 0;
            int height = 0;
            std::string output_path;
            std::string format;
            int jpeg_quality = 94;
            bool write_exif_meta = false;
            bool write_focal_tags = false;
            double t_s = 0.0;
            double exposure_s = 0.02;
            double zoom = 1.0;
            int f35_mm = 26;
            double f_phys_mm = 5.7;
        };

        bool IsHDRVideoTrack(AVAssetTrack *track)
        {
            NSArray *descs = track.formatDescriptions;
            for (id item in descs)
            {
                CMFormatDescriptionRef fd = (__bridge CMFormatDescriptionRef)item;
                if (!fd) continue;
                const FourCharCode sub = CMFormatDescriptionGetMediaSubType(fd);
                if (sub == 'dvh1' || sub == 'dvhe' || sub == 'dvav' || sub == 'dva1')
                    return true;
                CFPropertyListRef xfer = CMFormatDescriptionGetExtension(
                    fd, kCMFormatDescriptionExtension_TransferFunction);
                if (xfer && CFGetTypeID(xfer) == CFStringGetTypeID())
                {
                    CFStringRef s = static_cast<CFStringRef>(xfer);
                    if (CFEqual(s, kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG) ||
                        CFEqual(s, kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ) ||
                        CFEqual(s, kCMFormatDescriptionTransferFunction_ITU_R_2020))
                    {
                        return true;
                    }
                }
                CFPropertyListRef prim = CMFormatDescriptionGetExtension(
                    fd, kCMFormatDescriptionExtension_ColorPrimaries);
                if (prim && CFGetTypeID(prim) == CFStringGetTypeID())
                {
                    CFStringRef ps = static_cast<CFStringRef>(prim);
                    if (CFEqual(ps, kCMFormatDescriptionColorPrimaries_ITU_R_2020) ||
                        CFEqual(ps, kCMFormatDescriptionColorPrimaries_P3_D65))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        bool IsPixelBufferBT601(CVPixelBufferRef pb)
        {
            bool bt601 = false;
            CFTypeRef mat_ref = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, nullptr);
            if (mat_ref)
            {
                if (CFGetTypeID(mat_ref) == CFStringGetTypeID())
                {
                    CFStringRef mat = static_cast<CFStringRef>(mat_ref);
                    if (CFEqual(mat, kCVImageBufferYCbCrMatrix_ITU_R_601_4) ||
                        CFEqual(mat, kCVImageBufferYCbCrMatrix_SMPTE_240M_1995))
                    {
                        bt601 = true;
                    }
                }
                CFRelease(mat_ref);
            }
            return bt601;
        }

        double ComputeLaplacianVarianceYPlane(const unsigned char *y_plane, int w, int h, int stride)
        {
            if (!y_plane || w < 3 || h < 3 || stride < w)
                return 0.0;
            cv::Mat lap;
            const cv::Mat gray(h, w, CV_8UC1, const_cast<unsigned char *>(y_plane), static_cast<std::size_t>(stride));
            cv::Laplacian(gray, lap, CV_16S);
            std::int64_t sum = 0;
            std::int64_t sq_sum = 0;
            for (int r = 0; r < lap.rows; ++r)
            {
                const int16_t *row = lap.ptr<int16_t>(r);
                for (int c = 0; c < lap.cols; ++c)
                {
                    const std::int64_t v = static_cast<std::int64_t>(row[c]);
                    sum += v;
                    sq_sum += v * v;
                }
            }
            const double n = static_cast<double>(static_cast<std::int64_t>(lap.rows) * static_cast<std::int64_t>(lap.cols));
            const double mean = static_cast<double>(sum) / n;
            const double var = static_cast<double>(sq_sum) / n - mean * mean;
            return var > 0.0 ? var : 0.0;
        }

        void BuildUprightAnalysisGray(
            const cv::Mat &raw_gray,
            int rot_deg,
            int target_max_edge,
            cv::Mat &out_gray)
        {
            const int longest = std::max(raw_gray.cols, raw_gray.rows);
            cv::Mat small;
            if (target_max_edge > 0 && longest > target_max_edge)
            {
                const double scale = static_cast<double>(target_max_edge) / static_cast<double>(longest);
                const int nw = std::max(32, static_cast<int>(std::llround(raw_gray.cols * scale)));
                const int nh = std::max(32, static_cast<int>(std::llround(raw_gray.rows * scale)));
                cv::resize(raw_gray, small, cv::Size(nw, nh), 0.0, 0.0, cv::INTER_AREA);
            }
            else
            {
                small = raw_gray;
            }
            if (rot_deg == 90)
                cv::rotate(small, out_gray, cv::ROTATE_90_CLOCKWISE);
            else if (rot_deg == 180)
                cv::rotate(small, out_gray, cv::ROTATE_180);
            else if (rot_deg == 270)
                cv::rotate(small, out_gray, cv::ROTATE_90_COUNTERCLOCKWISE);
            else
                out_gray = small;
            if (!out_gray.isContinuous())
                out_gray = out_gray.clone();
        }

        int RotationDegreesFromTransform(CGAffineTransform t)
        {
            const double angle_rad = std::atan2(static_cast<double>(t.b), static_cast<double>(t.a));
            int deg = static_cast<int>(std::llround(angle_rad * 180.0 / 3.14159265358979323846));
            deg = ((deg % 360) + 360) % 360;
            if (deg == 90 || deg == 180 || deg == 270)
                return deg;
            return 0;
        }

        bool WriteImageWithExif(
            const std::vector<unsigned char> &bgra,
            int w,
            int h,
            const std::string &output_path,
            const std::string &format,
            int jpeg_quality,
            bool write_exif_meta,
            bool write_focal_tags,
            NSString *qt_make,
            NSString *qt_model,
            NSString *qt_soft,
            NSString *qt_lens,
            NSDate *base_date,
            NSDateFormatter *exif_dt_fmt,
            double t_s,
            double exposure_s,
            double zoom,
            int f35_mm,
            double f_phys_mm)
        {
            if (bgra.empty() || w <= 0 || h <= 0)
                return false;

            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            if (!cs)
                return false;

            CGDataProviderRef provider = CGDataProviderCreateWithData(
                nullptr, bgra.data(), bgra.size(), nullptr);
            if (!provider)
            {
                CGColorSpaceRelease(cs);
                return false;
            }
            const CGBitmapInfo bmp_info = static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst) |
                                          static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little);
            CGImageRef cg = CGImageCreate(
                static_cast<size_t>(w),
                static_cast<size_t>(h),
                8,
                32,
                static_cast<size_t>(w) * 4U,
                cs,
                bmp_info,
                provider,
                nullptr,
                false,
                kCGRenderingIntentDefault);
            CGDataProviderRelease(provider);
            CGColorSpaceRelease(cs);
            if (!cg)
                return false;

            NSString *nsPath = [NSString stringWithUTF8String:output_path.c_str()];
            NSURL *url = [NSURL fileURLWithPath:nsPath];
            CFStringRef uti = (format == "png") ? CFSTR("public.png") : CFSTR("public.jpeg");
            CGImageDestinationRef dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, uti, 1, nullptr);
            if (!dest)
            {
                CGImageRelease(cg);
                return false;
            }

            NSMutableDictionary *props = [NSMutableDictionary dictionary];
            if (format != "png")
            {
                double q = static_cast<double>(std::clamp(jpeg_quality, 1, 100)) / 100.0;
                props[(__bridge NSString *)kCGImageDestinationLossyCompressionQuality] = @(q);
            }
            props[(__bridge NSString *)kCGImagePropertyOrientation] = @1;

            if (write_exif_meta)
            {
                NSDate *frameDate = [base_date dateByAddingTimeInterval:t_s];
                NSString *dtStr = [exif_dt_fmt stringFromDate:frameDate] ?: @"";
                double frac = t_s - std::floor(t_s);
                if (frac < 0.0) frac = 0.0;
                NSString *subsec = [NSString stringWithFormat:@"%03d", static_cast<int>(frac * 1000.0)];

                NSMutableDictionary *tiffDict = [NSMutableDictionary dictionary];
                tiffDict[(__bridge NSString *)kCGImagePropertyTIFFDateTime] = dtStr;
                tiffDict[(__bridge NSString *)kCGImagePropertyTIFFOrientation] = @1;
                if (qt_make.length > 0) tiffDict[(__bridge NSString *)kCGImagePropertyTIFFMake] = qt_make;
                if (qt_model.length > 0) tiffDict[(__bridge NSString *)kCGImagePropertyTIFFModel] = qt_model;
                if (qt_soft.length > 0) tiffDict[(__bridge NSString *)kCGImagePropertyTIFFSoftware] = qt_soft;
                props[(__bridge NSString *)kCGImagePropertyTIFFDictionary] = tiffDict;

                NSMutableDictionary *exifDict = [NSMutableDictionary dictionary];
                exifDict[(__bridge NSString *)kCGImagePropertyExifDateTimeOriginal] = dtStr;
                exifDict[(__bridge NSString *)kCGImagePropertyExifDateTimeDigitized] = dtStr;
                exifDict[(__bridge NSString *)kCGImagePropertyExifSubsecTimeOriginal] = subsec;
                exifDict[(__bridge NSString *)kCGImagePropertyExifPixelXDimension] = @(w);
                exifDict[(__bridge NSString *)kCGImagePropertyExifPixelYDimension] = @(h);
                if (qt_make.length > 0) exifDict[(__bridge NSString *)kCGImagePropertyExifLensMake] = qt_make;
                if (qt_lens.length > 0) exifDict[(__bridge NSString *)kCGImagePropertyExifLensModel] = qt_lens;
                if (write_focal_tags)
                {
                    exifDict[(__bridge NSString *)kCGImagePropertyExifExposureTime] = @(exposure_s);
                    exifDict[(__bridge NSString *)kCGImagePropertyExifFocalLength] = @(f_phys_mm);
                    exifDict[(__bridge NSString *)kCGImagePropertyExifFocalLenIn35mmFilm] = @(f35_mm);
                    exifDict[(__bridge NSString *)kCGImagePropertyExifDigitalZoomRatio] = @(zoom);
                }
                props[(__bridge NSString *)kCGImagePropertyExifDictionary] = exifDict;
            }

            CGImageDestinationAddImage(dest, cg, (__bridge CFDictionaryRef)props);
            const bool finalized = CGImageDestinationFinalize(dest);
            CFRelease(dest);
            CGImageRelease(cg);
            return finalized;
        }
    } // namespace

    bool ExtractVideoWithAVFoundation(
        const std::string &video_path,
        const std::string &output_dir,
        const VideoExtractOptions &options,
        int source_idx,
        int starting_vid,
        int max_frames_budget,
        VideoSourceSummary &out_summary,
        std::vector<ExtractedFrameRecord> &out_frames,
        std::string &out_error)
    {
        @autoreleasepool
        {
            out_error.clear();
            out_frames.clear();
            out_summary = VideoSourceSummary{};
            out_summary.video_path = video_path;
            out_summary.backend = "avfoundation";

            NSString *nsVideoPath = [NSString stringWithUTF8String:video_path.c_str()];
            if (!nsVideoPath)
            {
                out_error = "Invalid UTF-8 video path";
                return false;
            }
            NSURL *url = [NSURL fileURLWithPath:nsVideoPath];
            AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
            if (!asset)
            {
                out_error = "Failed to open AVURLAsset";
                return false;
            }

            NSArray<AVAssetTrack *> *videoTracks = [asset tracksWithMediaType:AVMediaTypeVideo];
            if (videoTracks.count == 0)
            {
                out_error = "No video track found in asset";
                return false;
            }
            AVAssetTrack *track = videoTracks.firstObject;

            const double fps = track.nominalFrameRate > 0.0f
                ? static_cast<double>(track.nominalFrameRate)
                : 30.0;
            const double dur_s = CMTimeGetSeconds(asset.duration);
            const CGSize natSize = track.naturalSize;
            const int raw_w = static_cast<int>(std::llround(natSize.width));
            const int raw_h = static_cast<int>(std::llround(natSize.height));
            const int rot_deg = options.apply_display_transform
                ? RotationDegreesFromTransform(track.preferredTransform)
                : 0;

            NSString *qtMake = @"";
            NSString *qtModel = @"";
            NSString *qtSoft = @"";
            NSString *qtCreate = @"";
            NSString *qtLens = @"";
            bool hasQtF35 = false;
            double qtF35 = 26.0;

            NSMutableArray<AVMetadataItem *> *allMetaItems = [NSMutableArray array];
            if (asset.metadata.count > 0)
                [allMetaItems addObjectsFromArray:asset.metadata];
            for (AVMetadataFormat fmt in track.availableMetadataFormats)
            {
                NSArray<AVMetadataItem *> *trItems = [track metadataForFormat:fmt];
                if (trItems.count > 0)
                    [allMetaItems addObjectsFromArray:trItems];
            }
            if (track.metadata.count > 0)
                [allMetaItems addObjectsFromArray:track.metadata];

            for (AVMetadataItem *item in allMetaItems)
            {
                NSString *key = item.identifier.lowercaseString;
                if (!key) continue;
                if ([key hasSuffix:@".make"] && item.stringValue) { qtMake = item.stringValue; }
                else if ([key hasSuffix:@".model"] && ![key containsString:@"lens"] && item.stringValue) { qtModel = item.stringValue; }
                else if ([key hasSuffix:@".software"] && item.stringValue) { qtSoft = item.stringValue; }
                else if ([key hasSuffix:@".creationdate"] && item.stringValue) { qtCreate = item.stringValue; }
                else if ([key hasSuffix:@"focal_length_35mm"] || [key hasSuffix:@"focal_length.35mm_equivalent"])
                {
                    double val = item.numberValue ? item.numberValue.doubleValue : (item.stringValue ? item.stringValue.doubleValue : 0.0);
                    if (std::isfinite(val) && val > 0.0) { qtF35 = val; hasQtF35 = true; }
                }
                else if (([key hasSuffix:@"lens_model"] || [key hasSuffix:@"lens.model"]) && item.stringValue) { qtLens = item.stringValue; }
            }

            std::vector<LivePhotoSample> liveMeta;
            for (AVAssetTrack *mTrack in [asset tracksWithMediaType:AVMediaTypeMetadata])
            {
                NSError *metaErr = nil;
                AVAssetReader *mr = [AVAssetReader assetReaderWithAsset:asset error:&metaErr];
                if (!mr || metaErr) continue;
                AVAssetReaderTrackOutput *mo = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:mTrack outputSettings:nil];
                AVAssetReaderOutputMetadataAdaptor *ad = [AVAssetReaderOutputMetadataAdaptor assetReaderOutputMetadataAdaptorWithAssetReaderTrackOutput:mo];
                if (![mr canAddOutput:mo]) continue;
                [mr addOutput:mo];
                if (![mr startReading]) continue;

                std::vector<LivePhotoSample> cand;
                while (AVTimedMetadataGroup *grp = [ad nextTimedMetadataGroup])
                {
                    const double pts_s = CMTimeGetSeconds(grp.timeRange.start);
                    for (AVMetadataItem *item in grp.items)
                    {
                        NSString *ident = item.identifier ?: @"";
                        if ([ident rangeOfString:@"live-photo-info"].location == NSNotFound) continue;
                        NSData *d = item.dataValue;
                        if (!d || d.length < 40) continue;
                        const unsigned char *bytes = static_cast<const unsigned char *>(d.bytes);
                        uint32_t ver = 0;
                        float eVal = 0.0f, zVal = 1.0f;
                        std::memcpy(&ver, bytes, 4);
                        if (ver == 3)
                        {
                            std::memcpy(&eVal, bytes + 4, 4);
                            std::memcpy(&zVal, bytes + 32, 4);
                            LivePhotoSample s;
                            s.pts_s = std::isfinite(pts_s) ? pts_s : 0.0;
                            s.exposure_s = (eVal > 1e-5f && eVal < 2.0f) ? static_cast<double>(eVal) : 0.02;
                            s.zoom = (zVal >= 0.45f && zVal <= 30.0f) ? static_cast<double>(zVal) : 1.0;
                            cand.push_back(s);
                        }
                    }
                }
                if (!cand.empty())
                {
                    std::stable_sort(cand.begin(), cand.end(),
                                     [](const LivePhotoSample &a, const LivePhotoSample &b) { return a.pts_s < b.pts_s; });
                    liveMeta = std::move(cand);
                    break;
                }
            }

            double minZ = 1.0;
            double refZoom = 1.0;
            if (!liveMeta.empty())
            {
                refZoom = (liveMeta.front().zoom > 0.1) ? liveMeta.front().zoom : 1.0;
                minZ = liveMeta.front().zoom;
                for (const auto &lm : liveMeta)
                    minZ = std::min(minZ, lm.zoom);
            }

            const int disp_w = (rot_deg == 90 || rot_deg == 270) ? raw_h : raw_w;
            const int disp_h = (rot_deg == 90 || rot_deg == 270) ? raw_w : raw_h;
            double baseF35 = 26.0;
            if (hasQtF35)
                baseF35 = qtF35;
            else if (options.default_fov_deg > 0.0 && options.default_fov_deg < 179.0)
                baseF35 = ComputeF35FromFov(options.default_fov_deg, disp_w, disp_h);
            else if (!liveMeta.empty() && minZ <= 1.05 && [qtModel rangeOfString:@"13"].location != NSNotFound)
                baseF35 = 14.0;
            else if (!liveMeta.empty() && minZ < 0.85)
                baseF35 = 14.0;

            const double basePhys = (baseF35 < 18.0) ? 1.57 : 5.7;
            const bool hasFocalMeta = hasQtF35 || !liveMeta.empty();
            const bool hasDeviceMeta = (qtMake.length > 0 || qtModel.length > 0 || qtLens.length > 0 || qtCreate.length > 0);
            NSString *lensStr = (qtLens.length > 0)
                ? qtLens
                : ((hasFocalMeta && qtModel.length > 0)
                    ? [NSString stringWithFormat:@"%@ back camera %.2fmm f/1.8", qtModel, basePhys]
                    : @"");

            NSISO8601DateFormatter *isoFmt = [[NSISO8601DateFormatter alloc] init];
            NSDate *baseDate = (qtCreate.length > 0 ? [isoFmt dateFromString:qtCreate] : nil) ?: [NSDate date];

            NSError *readErr = nil;
            AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&readErr];
            if (!reader || readErr)
            {
                out_error = readErr ? readErr.localizedDescription.UTF8String : "Failed to create AVAssetReader";
                return false;
            }

            const bool is_hdr_track = IsHDRVideoTrack(track);
            NSDictionary *settings = is_hdr_track
                ? @{
                    (NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
                    AVVideoColorPropertiesKey : @{
                        AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
                        AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
                        AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2,
                    },
                }
                : @{
                    (NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                };
            AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:settings];
            out.alwaysCopiesSampleData = NO;
            if (![reader canAddOutput:out])
            {
                out_error = "AVAssetReader cannot add video output";
                return false;
            }
            [reader addOutput:out];
            if (![reader startReading])
            {
                out_error = reader.error ? reader.error.localizedDescription.UTF8String : "AVAssetReader failed to start reading";
                return false;
            }

            const double eff_start = std::max(0.0, options.start_time_sec);
            const double eff_end = (options.end_time_sec > 0.0 && dur_s > 0.0)
                ? std::min(options.end_time_sec, dur_s)
                : (options.end_time_sec > 0.0 ? options.end_time_sec : dur_s);
            const double est_span_s = std::max(0.0, eff_end - eff_start);
            const double est_total_in_range = (fps > 0.0 && est_span_s > 0.0) ? (est_span_s * fps) : 0.0;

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
            std::unique_ptr<SmartKeyframeSelector> smart_selector;
            SmartKeyframeConfig smart_cfg;
            if (smart_mode)
            {
                smart_selector = std::make_unique<SmartKeyframeSelector>(options);
                smart_cfg = SmartKeyframeSelector::ResolveConfig(options);
            }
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
            std::deque<EncodeJob> job_queue;
            bool stop_workers = false;
            std::atomic<bool> worker_error{false};
            std::mutex err_mtx;
            std::string worker_error_msg;

            std::vector<std::thread> workers;
            workers.reserve(num_workers);
            for (std::size_t wi = 0; wi < num_workers; ++wi)
            {
                workers.emplace_back([&]() {
                    @autoreleasepool
                    {
                        NSDateFormatter *workerFmt = [[NSDateFormatter alloc] init];
                        workerFmt.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
                        workerFmt.dateFormat = @"yyyy:MM:dd HH:mm:ss";

                        while (true)
                        {
                            EncodeJob job;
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

                            @autoreleasepool
                            {
                                std::vector<unsigned char> mat_bgra;
                                const std::vector<unsigned char> *use_bgra = &job.bgra;
                                int w = job.width;
                                int h = job.height;
                                if (job.has_raw_frame && job.bgra.empty())
                                {
                                    if (!MaterializeRawFrameToUprightBGRA(
                                            job.raw_frame, job.max_image_edge, mat_bgra, w, h))
                                    {
                                        if (!worker_error.exchange(true))
                                        {
                                            std::lock_guard<std::mutex> elock(err_mtx);
                                            worker_error_msg = "Failed to materialize raw frame: " + job.output_path;
                                        }
                                        continue;
                                    }
                                    use_bgra = &mat_bgra;
                                }

                                if (!WriteImageWithExif(
                                        *use_bgra, w, h, job.output_path, job.format, job.jpeg_quality,
                                        job.write_exif_meta, job.write_focal_tags,
                                        qtMake, qtModel, qtSoft, lensStr, baseDate, workerFmt,
                                        job.t_s, job.exposure_s, job.zoom, job.f35_mm, job.f_phys_mm))
                                {
                                    if (!worker_error.exchange(true))
                                    {
                                        std::lock_guard<std::mutex> elock(err_mtx);
                                        worker_error_msg = "Failed to write extracted frame: " + job.output_path;
                                    }
                                }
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
            PendingCandidate pending;
            bool write_error = false;
            std::uint32_t out_w_final = static_cast<std::uint32_t>(disp_w);
            std::uint32_t out_h_final = static_cast<std::uint32_t>(disp_h);

            auto flushCandidate = [&](PendingCandidate &cand, bool enforce_min_sharp = true) -> bool {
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

                const double eff_zoom = options.preserve_timed_exif ? cand.zoom : 1.0;
                const double rel_zoom = (hasQtF35 && refZoom > 0.1) ? (eff_zoom / refZoom) : eff_zoom;
                const double eff_exp = options.preserve_timed_exif ? cand.exposure_s : 0.02;
                const bool use_timed_focal = options.preserve_timed_exif && hasFocalMeta;
                const bool use_fov_override = (options.default_fov_deg > 0.0 && options.default_fov_deg < 179.0);
                const double fx_px = use_timed_focal
                    ? std::round(ComputeFocalLengthPxFromF35(std::max(8.0, baseF35 * rel_zoom), cand.width, cand.height) * 100.0) / 100.0
                    : (use_fov_override
                        ? std::round(ComputeFocalLengthPxFromFov(options.default_fov_deg, cand.width, cand.height) * 100.0) / 100.0
                        : std::round(ComputeFocalLengthPxFromF35(baseF35, cand.width, cand.height) * 100.0) / 100.0);
                const int f35 = use_timed_focal
                    ? std::max(8, static_cast<int>(std::llround(baseF35 * rel_zoom)))
                    : std::max(1, static_cast<int>(std::llround((fx_px / static_cast<double>(std::max(cand.width, cand.height))) * 36.0)));
                const double f_phys = std::round(basePhys * rel_zoom * 100.0) / 100.0;
                const bool write_focal_tags = use_timed_focal || use_fov_override;
                const bool write_exif_meta = options.preserve_timed_exif && (hasDeviceMeta || write_focal_tags);

                EncodeJob job;
                job.bgra = std::move(cand.bgra);
                job.raw_frame = std::move(cand.raw_frame);
                job.has_raw_frame = cand.has_raw_frame;
                job.max_image_edge = options.max_image_edge;
                job.width = cand.width;
                job.height = cand.height;
                job.output_path = full_path;
                job.format = ext;
                job.jpeg_quality = options.jpeg_quality;
                job.write_exif_meta = write_exif_meta;
                job.write_focal_tags = write_focal_tags;
                job.t_s = cand.t_s;
                job.exposure_s = eff_exp;
                job.zoom = eff_zoom;
                job.f35_mm = f35;
                job.f_phys_mm = f_phys;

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

                out_w_final = static_cast<std::uint32_t>(cand.width);
                out_h_final = static_cast<std::uint32_t>(cand.height);

                ExtractedFrameRecord rec;
                rec.vid = vid;
                rec.source_idx = source_idx;
                rec.raw_idx = cand.raw_idx;
                rec.t_s = std::round(cand.t_s * 1000.0) / 1000.0;
                rec.zoom = std::round(eff_zoom * 10000.0) / 10000.0;
                rec.exposure_s = eff_exp;
                rec.f35_mm = f35;
                rec.exif_fx_px = fx_px;
                rec.sharpness_laplacian = std::round(cand.sharpness * 100.0) / 100.0;
                rec.parallax_px = std::round(cand.parallax_px * 100.0) / 100.0;
                rec.overlap_ratio = std::round(cand.overlap_ratio * 10000.0) / 10000.0;
                rec.motion_type = cand.motion_type.empty() ? "safety_anchor" : cand.motion_type;
                rec.width = out_w_final;
                rec.height = out_h_final;
                rec.file = fname;
                rec.full_path = full_path;
                rec.make = qtMake.UTF8String ?: "";
                rec.model = qtModel.UTF8String ?: "";
                rec.software = qtSoft.UTF8String ?: "";
                out_frames.push_back(std::move(rec));
                ++emitted;
                return true;
            };

            while (CMSampleBufferRef sb = [out copyNextSampleBuffer])
            {
                bool should_break = false;
                @autoreleasepool
                {
                    const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
                    double t_s = CMTimeGetSeconds(pts);
                    if (!std::isfinite(t_s))
                        t_s = static_cast<double>(raw_idx) / fps;

                    if (options.end_time_sec > 0.0 && t_s > options.end_time_sec + 1e-6)
                    {
                        should_break = true;
                    }
                    else if (t_s >= eff_start - 1e-6)
                    {
                        const long long win_idx = use_target_fps
                            ? static_cast<long long>(std::floor((t_s - eff_start) / dt + 1e-9))
                            : static_cast<long long>(std::floor(static_cast<double>(in_range_idx) / stride_step + 1e-9));

                        if (!smart_mode && options.sharpest_in_window && pending.has_data && win_idx > pending.win_idx)
                        {
                            if (!flushCandidate(pending))
                                should_break = true;
                            pending.has_data = false;
                            if (max_frames_budget > 0 && emitted >= max_frames_budget)
                                should_break = true;
                        }

                        const bool cruise_skip = enable_high_fps_cruise &&
                                                 cruise_skip_next &&
                                                 !smart_selector->ShouldPreferFullRate();
                        if (cruise_skip)
                            cruise_skip_next = false;

                        const bool need_decode = !should_break && !cruise_skip && (
                            smart_mode ||
                            options.sharpest_in_window ||
                            (win_idx > last_emitted_win && (max_frames_budget <= 0 || emitted < max_frames_budget)));

                        if (need_decode)
                        {
                            const auto dec_t0 = std::chrono::steady_clock::now();
                            CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
                            if (pb)
                            {
                                CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                                const OSType pf = CVPixelBufferGetPixelFormatType(pb);
                                const bool is_nv12 = (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                                                      pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
                                const bool is_full_range = (pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
                                const bool is_bt601 = is_nv12 ? IsPixelBufferBT601(pb) : false;
                                const int pb_w = static_cast<int>(CVPixelBufferGetWidth(pb));
                                const int pb_h = static_cast<int>(CVPixelBufferGetHeight(pb));

                                const int disp_w_cur = (rot_deg == 90 || rot_deg == 270) ? pb_h : pb_w;
                                const int disp_h_cur = (rot_deg == 90 || rot_deg == 270) ? pb_w : pb_h;
                                int out_w_cur = disp_w_cur;
                                int out_h_cur = disp_h_cur;
                                if (options.max_image_edge > 0 && std::max(out_w_cur, out_h_cur) > options.max_image_edge)
                                {
                                    const double sc = static_cast<double>(options.max_image_edge) /
                                                      static_cast<double>(std::max(out_w_cur, out_h_cur));
                                    out_w_cur = std::max(1, static_cast<int>(std::llround(out_w_cur * sc)));
                                    out_h_cur = std::max(1, static_cast<int>(std::llround(out_h_cur * sc)));
                                }

                                auto capture_raw = [&]() -> RawFrameBuffer {
                                    RawFrameBuffer buf;
                                    if (pb_w <= 0 || pb_h <= 0) return buf;
                                    buf.raw_w = pb_w;
                                    buf.raw_h = pb_h;
                                    buf.rotation_cw_deg = rot_deg;
                                    buf.is_full_range = is_full_range;
                                    buf.is_bt601 = is_bt601;
                                    if (is_nv12)
                                    {
                                        buf.format = RawPixelFormat::NV12;
                                        const unsigned char *y_src = static_cast<const unsigned char *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                                        const int y_stride = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pb, 0));
                                        const unsigned char *uv_src = static_cast<const unsigned char *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                                        const int uv_stride = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
                                        if (!y_src || !uv_src || y_stride < pb_w) return {};
                                        const int uv_w = (pb_w + 1) / 2;
                                        const int uv_h = (pb_h + 1) / 2;
                                        const std::size_t uv_row_bytes = static_cast<std::size_t>(uv_w) * 2U;
                                        if (uv_stride < static_cast<int>(uv_row_bytes)) return {};
                                        const std::size_t y_bytes = static_cast<std::size_t>(pb_w) * static_cast<std::size_t>(pb_h);
                                        buf.data.resize(y_bytes + uv_row_bytes * static_cast<std::size_t>(uv_h));
                                        unsigned char *y_dst = buf.data.data();
                                        if (y_stride == pb_w)
                                        {
                                            std::memcpy(y_dst, y_src, y_bytes);
                                        }
                                        else
                                        {
                                            for (int r = 0; r < pb_h; ++r)
                                                std::memcpy(y_dst + static_cast<std::size_t>(r) * static_cast<std::size_t>(pb_w),
                                                            y_src + static_cast<std::size_t>(r) * static_cast<std::size_t>(y_stride),
                                                            static_cast<std::size_t>(pb_w));
                                        }
                                        unsigned char *uv_dst = y_dst + y_bytes;
                                        if (uv_stride == static_cast<int>(uv_row_bytes))
                                        {
                                            std::memcpy(uv_dst, uv_src, uv_row_bytes * static_cast<std::size_t>(uv_h));
                                        }
                                        else
                                        {
                                            for (int r = 0; r < uv_h; ++r)
                                                std::memcpy(uv_dst + static_cast<std::size_t>(r) * uv_row_bytes,
                                                            uv_src + static_cast<std::size_t>(r) * static_cast<std::size_t>(uv_stride),
                                                            uv_row_bytes);
                                        }
                                    }
                                    else
                                    {
                                        buf.format = RawPixelFormat::BGRA;
                                        const unsigned char *base = static_cast<const unsigned char *>(CVPixelBufferGetBaseAddress(pb));
                                        const int stride = static_cast<int>(CVPixelBufferGetBytesPerRow(pb));
                                        const std::size_t row_bytes = static_cast<std::size_t>(pb_w) * 4U;
                                        if (!base || stride < static_cast<int>(row_bytes)) return {};
                                        buf.data.resize(row_bytes * static_cast<std::size_t>(pb_h));
                                        if (stride == static_cast<int>(row_bytes))
                                        {
                                            std::memcpy(buf.data.data(), base, row_bytes * static_cast<std::size_t>(pb_h));
                                        }
                                        else
                                        {
                                            for (int r = 0; r < pb_h; ++r)
                                                std::memcpy(buf.data.data() + static_cast<std::size_t>(r) * row_bytes,
                                                            base + static_cast<std::size_t>(r) * static_cast<std::size_t>(stride),
                                                            row_bytes);
                                        }
                                    }
                                    return buf;
                                };

                                LivePhotoSample lm;
                                if (options.preserve_timed_exif && !liveMeta.empty())
                                {
                                    auto it = std::lower_bound(
                                        liveMeta.begin(), liveMeta.end(), t_s,
                                        [](const LivePhotoSample &s, double target_t) { return s.pts_s < target_t; });
                                    if (it == liveMeta.end())
                                        lm = liveMeta.back();
                                    else if (it == liveMeta.begin())
                                        lm = *it;
                                    else
                                    {
                                        auto prev = std::prev(it);
                                        lm = (std::abs(it->pts_s - t_s) < std::abs(t_s - prev->pts_s)) ? *it : *prev;
                                    }
                                }

                                if (smart_mode && pb_w > 0 && pb_h > 0)
                                {
                                    cv::Mat raw_gray;
                                    if (is_nv12)
                                    {
                                        const unsigned char *y_src = static_cast<const unsigned char *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                                        const int y_stride = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pb, 0));
                                        if (y_src && y_stride >= pb_w)
                                            raw_gray = cv::Mat(pb_h, pb_w, CV_8UC1, const_cast<unsigned char *>(y_src), static_cast<std::size_t>(y_stride));
                                    }
                                    else
                                    {
                                        const unsigned char *base = static_cast<const unsigned char *>(CVPixelBufferGetBaseAddress(pb));
                                        const int stride = static_cast<int>(CVPixelBufferGetBytesPerRow(pb));
                                        if (base && stride >= pb_w * 4)
                                        {
                                            const cv::Mat bgra_view(pb_h, pb_w, CV_8UC4, const_cast<unsigned char *>(base), static_cast<std::size_t>(stride));
                                            cv::cvtColor(bgra_view, raw_gray, cv::COLOR_BGRA2GRAY);
                                        }
                                    }

                                    cv::Mat ana_gray;
                                    if (!raw_gray.empty())
                                    {
                                        const int ana_target = std::min(smart_cfg.analysis_max_edge, std::max(out_w_cur, out_h_cur));
                                        BuildUprightAnalysisGray(raw_gray, rot_deg, ana_target, ana_gray);
                                        // Stretch limited-range (420v) luma [16, 235] -> [0, 255] on the tiny
                                        // analysis image so KLT/corners/Laplacian match BGRA dynamic range.
                                        if (is_nv12 && !is_full_range && !ana_gray.empty())
                                        {
                                            constexpr double kScale = 255.0 / 219.0;
                                            constexpr double kShift = -16.0 * kScale;
                                            ana_gray.convertTo(ana_gray, CV_8U, kScale, kShift);
                                        }
                                    }
                                    const auto sel_t0 = std::chrono::steady_clock::now();
                                    decode_s += std::chrono::duration<double>(sel_t0 - dec_t0).count();

                                    if (!ana_gray.empty())
                                    {
                                        SmartCandidateInfo sc;
                                        sc.raw_idx = raw_idx;
                                        sc.t_s = t_s;
                                        sc.exposure_s = lm.exposure_s;
                                        sc.zoom = lm.zoom;
                                        sc.width = out_w_cur;
                                        sc.height = out_h_cur;
                                        sc.scale_to_output = static_cast<double>(std::max(out_w_cur, out_h_cur)) /
                                                             static_cast<double>(std::max(ana_gray.cols, ana_gray.rows));
                                        std::vector<SmartEmittedFrame> ready;
                                        smart_selector->PushFrameWithGray(
                                            sc, ana_gray.data, ana_gray.cols, ana_gray.rows,
                                            static_cast<int>(ana_gray.step), capture_raw, ready);
                                        if (enable_high_fps_cruise)
                                            cruise_skip_next = !smart_selector->ShouldPreferFullRate();
                                        select_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - sel_t0).count();
                                        for (auto &sf : ready)
                                        {
                                            PendingCandidate imm;
                                            imm.has_data = true;
                                            imm.raw_idx = sf.raw_idx;
                                            imm.t_s = sf.t_s;
                                            imm.sharpness = sf.sharpness_laplacian;
                                            imm.parallax_px = sf.parallax_px;
                                            imm.overlap_ratio = sf.overlap_ratio;
                                            imm.motion_type = std::move(sf.motion_type);
                                            imm.exposure_s = sf.exposure_s;
                                            imm.zoom = sf.zoom;
                                            imm.width = sf.width;
                                            imm.height = sf.height;
                                            imm.bgra = std::move(sf.bgra);
                                            imm.raw_frame = std::move(sf.raw_frame);
                                            imm.has_raw_frame = sf.has_raw_frame;
                                            if (!flushCandidate(imm, false))
                                            {
                                                should_break = true;
                                                break;
                                            }
                                            if (max_frames_budget > 0 && emitted >= max_frames_budget)
                                            {
                                                should_break = true;
                                                break;
                                            }
                                        }
                                    }
                                    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                                }
                                else if (pb_w > 0 && pb_h > 0)
                                {
                                    double sharpness = 0.0;
                                    const bool need_sharp = options.sharpest_in_window || options.min_sharpness_laplacian > 0.0;
                                    if (need_sharp)
                                    {
                                        if (is_nv12)
                                        {
                                            const unsigned char *y_src = static_cast<const unsigned char *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                                            const int y_stride = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pb, 0));
                                            sharpness = ComputeLaplacianVarianceYPlane(y_src, pb_w, pb_h, y_stride);
                                        }
                                        else
                                        {
                                            const unsigned char *base = static_cast<const unsigned char *>(CVPixelBufferGetBaseAddress(pb));
                                            const int stride = static_cast<int>(CVPixelBufferGetBytesPerRow(pb));
                                            sharpness = ComputeLaplacianVarianceBGRA(base, pb_w, pb_h, stride);
                                        }
                                    }
                                    RawFrameBuffer raw_buf;
                                    const bool need_raw = !options.sharpest_in_window ||
                                        !pending.has_data || win_idx > pending.win_idx || sharpness > pending.sharpness;
                                    if (need_raw)
                                        raw_buf = capture_raw();
                                    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                                    decode_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - dec_t0).count();

                                    if (!raw_buf.empty())
                                    {
                                        if (options.sharpest_in_window)
                                        {
                                            if (!pending.has_data || win_idx > pending.win_idx || sharpness > pending.sharpness)
                                            {
                                                pending.has_data = true;
                                                pending.win_idx = win_idx;
                                                pending.raw_idx = raw_idx;
                                                pending.t_s = t_s;
                                                pending.sharpness = sharpness;
                                                pending.exposure_s = lm.exposure_s;
                                                pending.zoom = lm.zoom;
                                                pending.width = out_w_cur;
                                                pending.height = out_h_cur;
                                                pending.bgra.clear();
                                                pending.raw_frame = std::move(raw_buf);
                                                pending.has_raw_frame = true;
                                            }
                                        }
                                        else
                                        {
                                            PendingCandidate imm;
                                            imm.has_data = true;
                                            imm.win_idx = win_idx;
                                            imm.raw_idx = raw_idx;
                                            imm.t_s = t_s;
                                            imm.sharpness = sharpness;
                                            imm.exposure_s = lm.exposure_s;
                                            imm.zoom = lm.zoom;
                                            imm.width = out_w_cur;
                                            imm.height = out_h_cur;
                                            imm.raw_frame = std::move(raw_buf);
                                            imm.has_raw_frame = true;
                                            const int before_emitted = emitted;
                                            if (!flushCandidate(imm))
                                                should_break = true;
                                            if (emitted > before_emitted)
                                                last_emitted_win = win_idx;
                                            if (max_frames_budget > 0 && emitted >= max_frames_budget)
                                                should_break = true;
                                        }
                                    }
                                }
                                else
                                {
                                    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                                }
                            }
                        }
                        ++in_range_idx;
                    }
                    ++raw_idx;
                }
                CFRelease(sb);
                if (should_break)
                    break;
            }

            if (smart_mode && smart_selector && !write_error &&
                (max_frames_budget <= 0 || emitted < max_frames_budget))
            {
                std::vector<SmartEmittedFrame> tail_ready;
                smart_selector->Finish(tail_ready);
                for (auto &sf : tail_ready)
                {
                    if (max_frames_budget > 0 && emitted >= max_frames_budget)
                        break;
                    PendingCandidate imm;
                    imm.has_data = true;
                    imm.raw_idx = sf.raw_idx;
                    imm.t_s = sf.t_s;
                    imm.sharpness = sf.sharpness_laplacian;
                    imm.parallax_px = sf.parallax_px;
                    imm.overlap_ratio = sf.overlap_ratio;
                    imm.motion_type = std::move(sf.motion_type);
                    imm.exposure_s = sf.exposure_s;
                    imm.zoom = sf.zoom;
                    imm.width = sf.width;
                    imm.height = sf.height;
                    imm.bgra = std::move(sf.bgra);
                    imm.raw_frame = std::move(sf.raw_frame);
                    imm.has_raw_frame = sf.has_raw_frame;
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
                         "[PoSDKVideoExtractor][AVF] decode_s=%.3f select_s=%.3f encode_wait_s=%.3f total_s=%.3f "
                         "raw_frames=%d raw_fps=%.1f emitted_frames=%d workers=%zu hdr_fallback=%d high_fps_cruise=%d\n",
                         decode_s, select_s, encode_wait_s, total_s,
                         raw_idx, raw_fps_eff, emitted, num_workers,
                         is_hdr_track ? 1 : 0, enable_high_fps_cruise ? 1 : 0);

            out_summary.make = qtMake.UTF8String ?: "";
            out_summary.model = qtModel.UTF8String ?: "";
            out_summary.software = qtSoft.UTF8String ?: "";
            out_summary.duration_s = std::round(dur_s * 100.0) / 100.0;
            out_summary.fps = std::round(fps * 1000.0) / 1000.0;
            out_summary.raw_width = static_cast<std::uint32_t>(raw_w);
            out_summary.raw_height = static_cast<std::uint32_t>(raw_h);
            out_summary.output_width = out_w_final;
            out_summary.output_height = out_h_final;
            out_summary.rotation_cw_deg = rot_deg;
            out_summary.raw_frames = raw_idx;
            out_summary.live_meta_count = static_cast<int>(liveMeta.size());

            if (out_frames.empty() && reader.status == AVAssetReaderStatusFailed)
            {
                out_error = reader.error ? reader.error.localizedDescription.UTF8String : "AVAssetReader failed";
                return false;
            }
            return true;
        }
    }

} // namespace PoSDK::video_extractor
