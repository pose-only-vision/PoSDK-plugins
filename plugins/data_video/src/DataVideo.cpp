// This file is part of PoSDK, a Pose-only Multiple View Geometry C++ library.
// Copyright (c) 2026 Qi Cai.
// Licensed under the Mozilla Public License Version 2.0.

#include "DataVideo.hpp"
#include <po_core/po_logger.hpp>
#include <po_core/posdk_register.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <unordered_set>

namespace fs = std::filesystem;

namespace PoSDKPlugin
{
    namespace
    {
        std::string LowerAscii(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            return value;
        }

        std::string TrimLine(std::string line)
        {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
                line.pop_back();
            return line;
        }

        const std::unordered_set<std::string> &SupportedVideoExtensions()
        {
            static const std::unordered_set<std::string> kExts = {
                ".mov", ".mp4", ".m4v", ".avi", ".mkv", ".webm"};
            return kExts;
        }

        bool HasValidContainerMagic(const std::string &ext_lower, const std::array<unsigned char, 16> &hdr, std::size_t nread)
        {
            if (ext_lower == ".mov" || ext_lower == ".mp4" || ext_lower == ".m4v")
            {
                if (nread < 8)
                    return false;
                const char *box = reinterpret_cast<const char *>(hdr.data() + 4);
                return std::memcmp(box, "ftyp", 4) == 0
                    || std::memcmp(box, "moov", 4) == 0
                    || std::memcmp(box, "wide", 4) == 0
                    || std::memcmp(box, "mdat", 4) == 0
                    || std::memcmp(box, "free", 4) == 0
                    || std::memcmp(box, "skip", 4) == 0
                    || std::memcmp(box, "pnot", 4) == 0;
            }
            if (ext_lower == ".avi")
            {
                if (nread < 12)
                    return false;
                return std::memcmp(hdr.data(), "RIFF", 4) == 0
                    && std::memcmp(hdr.data() + 8, "AVI ", 4) == 0;
            }
            if (ext_lower == ".mkv" || ext_lower == ".webm")
            {
                if (nread < 4)
                    return false;
                return hdr[0] == 0x1A && hdr[1] == 0x45
                    && hdr[2] == 0xDF && hdr[3] == 0xA3;
            }
            return false;
        }
    } // namespace

    bool DataVideo::IsSupportedVideoExtension(const std::string &ext_or_path)
    {
        if (ext_or_path.empty())
            return false;
        std::string ext = LowerAscii(ext_or_path);
        if (ext.front() != '.')
        {
            std::string parsed = LowerAscii(fs::path(ext_or_path).extension().string());
            if (!parsed.empty())
                ext = parsed;
            else
                ext = "." + ext;
        }
        return SupportedVideoExtensions().find(ext) != SupportedVideoExtensions().end();
    }

    bool DataVideo::ValidateVideoFile(const std::string &file_path)
    {
        if (file_path.empty())
            return false;
        std::error_code ec;
        const fs::path p(file_path);
        if (!fs::exists(p, ec) || ec || !fs::is_regular_file(p, ec) || ec)
            return false;
        const auto sz = fs::file_size(p, ec);
        if (ec || sz == 0)
            return false;
        const std::string ext = LowerAscii(p.extension().string());
        if (SupportedVideoExtensions().find(ext) == SupportedVideoExtensions().end())
            return false;
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs.is_open() || !ifs.good())
            return false;
        std::array<unsigned char, 16> hdr{};
        ifs.read(reinterpret_cast<char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        const std::size_t nread = static_cast<std::size_t>(ifs.gcount());
        return HasValidContainerMagic(ext, hdr, nread);
    }

    bool DataVideo::Save(const std::string &path,
                         const std::string &filename,
                         const std::string &extension)
    {
        (void)extension;
        if (video_paths_.empty())
        {
            LOG_WARNING_ZH << "[DataVideo] 无视频源可保存";
            LOG_WARNING_EN << "[DataVideo] No video paths to save";
            return false;
        }

        const fs::path base_dir = path.empty() ? fs::path(".") : fs::path(path);
        std::error_code ec;
        fs::create_directories(base_dir, ec);
        if (ec)
        {
            LOG_ERROR_ZH << "[DataVideo] 无法创建目录: " << base_dir.string();
            LOG_ERROR_EN << "[DataVideo] Cannot create directory: " << base_dir.string();
            return false;
        }

        std::string stem = filename.empty() ? "data_video" : filename;
        const std::string lower_stem = LowerAscii(stem);
        if (lower_stem.size() > 8 && lower_stem.substr(lower_stem.size() - 8) == ".vidlist")
            stem = stem.substr(0, stem.size() - 8);

        const fs::path full_path = base_dir / (stem + ".vidlist");
        std::ofstream ofs(full_path);
        if (!ofs.is_open())
        {
            LOG_ERROR_ZH << "[DataVideo] 无法写入文件: " << full_path.string();
            LOG_ERROR_EN << "[DataVideo] Cannot write file: " << full_path.string();
            return false;
        }

        ofs << video_paths_.size() << "\n";
        for (const auto &entry : video_paths_)
        {
            ofs << entry.video_path << "\t" << (entry.valid ? "1" : "0") << "\n";
        }
        ofs.close();

        LOG_DEBUG_ZH << "[DataVideo] 已保存 " << video_paths_.size() << " 条视频路径到 " << full_path.string();
        LOG_DEBUG_EN << "[DataVideo] Saved " << video_paths_.size() << " video paths to " << full_path.string();
        return ofs.good();
    }

    bool DataVideo::Load(const std::string &path,
                         const std::string &file_type)
    {
        LOG_DEBUG_ZH << "[DataVideo] 加载路径: " << path << " 文件类型: " << file_type;
        LOG_DEBUG_EN << "[DataVideo] Load path: " << path << " file type: " << file_type;

        video_paths_.clear();
        if (path.empty())
            return false;

        std::string norm_type = LowerAscii(file_type);
        if (!norm_type.empty() && norm_type.front() == '.')
            norm_type = norm_type.substr(1);

        const fs::path input_path(path);
        const std::string path_ext = LowerAscii(input_path.extension().string());
        std::error_code ec;

        // (c) Folder of videos (check directory before default "vidlist" fallback)
        if (norm_type == "folder" || fs::is_directory(input_path, ec))
        {
            AddVideosFromFolder(path);
            return !video_paths_.empty();
        }

        // (a) .vidlist manifest (count\n<path>\t<0|1>\n)
        if (path_ext == ".vidlist" ||
            (norm_type == "vidlist" && !IsSupportedVideoExtension(path_ext)))
        {
            std::ifstream ifs(input_path);
            if (!ifs.is_open())
            {
                LOG_ERROR_ZH << "[DataVideo] 无法打开 vidlist 文件: " << path;
                LOG_ERROR_EN << "[DataVideo] Cannot open vidlist file: " << path;
                return false;
            }

            std::string first_line;
            if (!std::getline(ifs, first_line))
                return false;
            first_line = TrimLine(first_line);
            std::size_t count = 0;
            try
            {
                std::size_t idx = 0;
                const long long parsed = std::stoll(first_line, &idx);
                if (parsed < 0 || idx != first_line.size())
                    return false;
                count = static_cast<std::size_t>(parsed);
            }
            catch (...)
            {
                return false;
            }

            const fs::path list_dir = input_path.parent_path();
            video_paths_.reserve(count);
            for (std::size_t i = 0; i < count; ++i)
            {
                std::string line;
                if (!std::getline(ifs, line))
                    break;
                line = TrimLine(line);
                if (line.empty())
                    continue;
                const auto tab_pos = line.find('\t');
                VideoSource src;
                if (tab_pos != std::string::npos)
                {
                    src.video_path = line.substr(0, tab_pos);
                    std::string rest = line.substr(tab_pos + 1);
                    const auto next_tab = rest.find('\t');
                    if (next_tab != std::string::npos)
                        rest = rest.substr(0, next_tab);
                    src.valid = (rest == "1" || LowerAscii(rest) == "true");
                }
                else
                {
                    src.video_path = line;
                    src.valid = true;
                }
                if (!src.video_path.empty())
                {
                    const fs::path vp(src.video_path);
                    if (!vp.is_absolute() && !list_dir.empty())
                    {
                        std::error_code rel_ec;
                        const fs::path resolved = list_dir / vp;
                        if (fs::exists(resolved, rel_ec))
                            src.video_path = resolved.string();
                    }
                    video_paths_.push_back(std::move(src));
                }
            }
            LOG_DEBUG_ZH << "[DataVideo] 从 vidlist 加载了 " << video_paths_.size() << " 条视频路径";
            LOG_DEBUG_EN << "[DataVideo] Loaded " << video_paths_.size() << " video paths from vidlist";
            return true;
        }

        // (b) Direct video file (.mov, .mp4, .m4v, .avi, .mkv, .webm)
        if (!IsSupportedVideoExtension(path_ext))
        {
            LOG_ERROR_ZH << "[DataVideo] 不支持的视频格式: " << path;
            LOG_ERROR_EN << "[DataVideo] Unsupported video format: " << path;
            return false;
        }
        if (!ValidateVideoFile(path))
        {
            LOG_ERROR_ZH << "[DataVideo] 视频文件校验失败（不存在、为空或容器头无效）: " << path;
            LOG_ERROR_EN << "[DataVideo] Video file validation failed (missing, empty, or invalid container magic): " << path;
            return false;
        }

        VideoSource src;
        src.video_path = fs::weakly_canonical(input_path, ec).string();
        if (ec || src.video_path.empty())
            src.video_path = input_path.string();
        src.valid = true;
        video_paths_.push_back(std::move(src));
        return true;
    }

    void DataVideo::AddVideosFromFolder(const std::string &folder_path)
    {
        video_paths_.clear();
        std::error_code ec;
        const fs::path dir(folder_path);
        if (!fs::exists(dir, ec) || ec || !fs::is_directory(dir, ec) || ec)
            return;

        std::vector<fs::path> candidates;
        for (const auto &entry : fs::directory_iterator(dir, ec))
        {
            if (ec)
                break;
            if (entry.is_regular_file(ec) && !ec)
            {
                const std::string ext = LowerAscii(entry.path().extension().string());
                if (SupportedVideoExtensions().find(ext) != SupportedVideoExtensions().end())
                    candidates.push_back(entry.path());
            }
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const fs::path &a, const fs::path &b) {
                      return a.filename().string() < b.filename().string();
                  });

        for (const auto &cand : candidates)
        {
            const std::string cand_str = cand.string();
            if (ValidateVideoFile(cand_str))
            {
                VideoSource src;
                src.video_path = cand_str;
                src.valid = true;
                video_paths_.push_back(std::move(src));
            }
        }

        if (video_paths_.empty())
        {
            LOG_WARNING_ZH << "[DataVideo] 警告: 在 " << folder_path << " 中未找到有效的视频文件";
            LOG_WARNING_EN << "[DataVideo] Warning: No valid video files found in " << folder_path;
        }
    }

REGISTRATION_PLUGIN(DataVideo, "data_video")
} // namespace PoSDKPlugin
