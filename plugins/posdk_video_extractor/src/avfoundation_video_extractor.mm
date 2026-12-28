#include "avfoundation_video_extractor.hpp"

#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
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
            double exposure_s = 0.02;
            double zoom = 1.0;
            int width = 0;
            int height = 0;
            std::vector<unsigned char> bgra;
        };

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

            const CGBitmapInfo bmp_info = static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst) |
                                          static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little);
            CGContextRef ctx = CGBitmapContextCreate(
                const_cast<unsigned char *>(bgra.data()),
                static_cast<size_t>(w),
                static_cast<size_t>(h),
                8,
                static_cast<size_t>(w) * 4U,
                cs,
                bmp_info);
            CGColorSpaceRelease(cs);
            if (!ctx)
                return false;

            CGImageRef cg = CGBitmapContextCreateImage(ctx);
            CGContextRelease(ctx);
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
            NSDateFormatter *exifDtFmt = [[NSDateFormatter alloc] init];
            exifDtFmt.dateFormat = @"yyyy:MM:dd HH:mm:ss";

            NSError *readErr = nil;
            AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&readErr];
            if (!reader || readErr)
            {
                out_error = readErr ? readErr.localizedDescription.UTF8String : "Failed to create AVAssetReader";
                return false;
            }

            NSDictionary *settings = @{
                (NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
                AVVideoColorPropertiesKey : @{
                    AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
                    AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
                    AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2,
                },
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

            const std::string ext = (options.image_format == "png") ? "png" : "jpg";
            int raw_idx = 0;
            int in_range_idx = 0;
            int emitted = 0;
            long long last_emitted_win = -1;
            PendingCandidate pending;
            bool write_error = false;
            std::uint32_t out_w_final = static_cast<std::uint32_t>(disp_w);
            std::uint32_t out_h_final = static_cast<std::uint32_t>(disp_h);

            auto flushCandidate = [&](const PendingCandidate &cand) -> bool {
                if (!cand.has_data) return true;
                if (max_frames_budget > 0 && emitted >= max_frames_budget) return true;
                if (options.min_sharpness_laplacian > 0.0 && cand.sharpness < options.min_sharpness_laplacian)
                    return true;

                const int vid = starting_vid + emitted;
                char fname_buf[64];
                std::snprintf(fname_buf, sizeof(fname_buf), "frame_%06d.%s", vid, ext.c_str());
                const std::string fname(fname_buf);
                const std::string full_path = (fs::path(output_dir) / fname).string();

                const double eff_zoom = options.preserve_timed_exif ? cand.zoom : 1.0;
                // QuickTime's focal_length.35mm_equivalent already reflects the clip's nominal
                // lens/zoom baseline; live-photo-info zoom is relative to the 0.5x ultra-wide
                // sensor on dual/triple-camera iPhones, so apply only relative zoom drift.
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

                if (!WriteImageWithExif(
                        cand.bgra, cand.width, cand.height, full_path, ext, options.jpeg_quality,
                        write_exif_meta, write_focal_tags,
                        qtMake, qtModel, qtSoft, lensStr, baseDate, exifDtFmt,
                        cand.t_s, eff_exp, eff_zoom, f35, f_phys))
                {
                    write_error = true;
                    out_error = "Failed to write extracted frame: " + full_path;
                    return false;
                }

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

                        if (options.sharpest_in_window && pending.has_data && win_idx > pending.win_idx)
                        {
                            if (!flushCandidate(pending))
                                should_break = true;
                            pending.has_data = false;
                            if (max_frames_budget > 0 && emitted >= max_frames_budget)
                                should_break = true;
                        }

                        const bool need_decode = !should_break && (
                            options.sharpest_in_window ||
                            (win_idx > last_emitted_win && (max_frames_budget <= 0 || emitted < max_frames_budget)));

                        if (need_decode)
                        {
                            CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
                            if (pb)
                            {
                                CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                                const unsigned char *base = static_cast<const unsigned char *>(CVPixelBufferGetBaseAddress(pb));
                                const int pb_w = static_cast<int>(CVPixelBufferGetWidth(pb));
                                const int pb_h = static_cast<int>(CVPixelBufferGetHeight(pb));
                                const int pb_stride = static_cast<int>(CVPixelBufferGetBytesPerRow(pb));

                                std::vector<unsigned char> bgra;
                                int cur_w = 0, cur_h = 0;
                                if (base && pb_w > 0 && pb_h > 0)
                                {
                                    ApplyOrthogonalTransformBGRA(base, pb_w, pb_h, pb_stride, rot_deg, bgra, cur_w, cur_h);
                                    ResizeBGRAIfNeeded(bgra, cur_w, cur_h, options.max_image_edge);
                                }
                                CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

                                if (!bgra.empty())
                                {
                                    double sharpness = 0.0;
                                    if (options.sharpest_in_window || options.min_sharpness_laplacian > 0.0)
                                        sharpness = ComputeLaplacianVarianceBGRA(bgra.data(), cur_w, cur_h, cur_w * 4);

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
                                            pending.width = cur_w;
                                            pending.height = cur_h;
                                            pending.bgra = std::move(bgra);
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
                                        imm.width = cur_w;
                                        imm.height = cur_h;
                                        imm.bgra = std::move(bgra);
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
                        }
                        ++in_range_idx;
                    }
                    ++raw_idx;
                }
                CFRelease(sb);
                if (should_break)
                    break;
            }

            if (options.sharpest_in_window && pending.has_data && (max_frames_budget <= 0 || emitted < max_frames_budget) && !write_error)
            {
                flushCandidate(pending);
                pending.has_data = false;
            }
            if (write_error)
                return false;

            out_summary.make = qtMake.UTF8String ?: "";
            out_summary.model = qtModel.UTF8String ?: "";
            out_summary.software = qtSoft.UTF8String ?: "";
            out_summary.duration_s = std::round(dur_s * 100.0) / 100.0;
            out_summary.fps = std::round(fps * 1000.0) / 1000.0;
            out_summary.raw_width = static_cast<std::uint32_t>(raw_w);
            out_summary.raw_height = static_cast<std::uint32_t>(raw_h);
            out_summary.output_width = out_w_final;
            out_summary.output_height = out_h_final;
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
