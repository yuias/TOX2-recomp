// The platform-independent part of host_file.h: files and folders inside a mounted disc image, and the helpers
// built on the OS calls.

#include "core/host_file.h"

#include <algorithm>
#include <system_error>

#include "core/disc_image.h"

namespace tox2::host {
namespace {

// Error numbers in the native error's place, for log lines; the kind is what callers act on.
std::unexpected<FileFailure> imageFailure(FileError kind) { return std::unexpected(FileFailure{kind, 0}); }

}  // namespace

std::expected<File, FileFailure> File::open(const std::filesystem::path& path, bool read, bool write, OpenMode mode) {
    const std::optional<detail::ImageHit> hit = detail::findInImage(path);
    if (!hit) return openNative(path, read, write, mode);
    // The image is read-only: creating, emptying or writing a file in it fails like on a read-only folder.
    if (hit->node == nullptr) {
        return imageFailure(mode == OpenMode::OpenExisting || mode == OpenMode::TruncateExisting
                                    ? FileError::NotFound
                                    : FileError::AccessDenied);
    }
    if (mode == OpenMode::CreateNew) return imageFailure(FileError::Exists);
    if (hit->node->is_dir || write || mode == OpenMode::CreateAlways || mode == OpenMode::TruncateExisting) {
        return imageFailure(FileError::AccessDenied);
    }
    auto file = openNative(hit->image, true, false, OpenMode::OpenExisting);
    if (!file) return file;
    Window window;
    for (const detail::ImageExtent& extent : hit->node->extents) window.extents.push_back({extent.offset, extent.size});
    window.size = hit->node->size;
    file->window_ = std::move(window);
    return file;
}

std::expected<std::uint64_t, FileFailure> File::read(std::uint8_t* data, std::uint64_t size) {
    if (!window_) return readNative(data, size);
    // A short count means the end of the file to callers, so a read that spans extents continues into the next.
    size = std::min({size, kMaxTransferBytes, window_->size - std::min(window_->pos, window_->size)});
    std::uint64_t done = 0;
    std::uint64_t start = 0;  // file offset of the current extent
    for (const Extent& extent : window_->extents) {
        if (done == size) break;
        const std::uint64_t pos = window_->pos + done;
        if (pos >= start + extent.size) {
            start += extent.size;
            continue;
        }
        const std::uint64_t within = pos - start;
        const std::uint64_t want = std::min(size - done, extent.size - within);
        if (auto sought = seekNative(static_cast<std::int64_t>(extent.offset + within), 0); !sought) {
            return std::unexpected(sought.error());
        }
        std::uint64_t got = 0;
        while (got < want) {
            const auto chunk = readNative(data + done + got, want - got);
            if (!chunk) return std::unexpected(chunk.error());
            if (*chunk == 0) break;  // the image ends early
            got += *chunk;
        }
        done += got;
        if (got < want) break;
        start += extent.size;
    }
    window_->pos += done;
    return done;
}

std::expected<std::uint64_t, FileFailure> File::seek(std::int64_t offset, int whence) {
    if (!window_) return seekNative(offset, whence);
    const std::int64_t origin = whence == 0   ? 0
                                : whence == 1 ? static_cast<std::int64_t>(window_->pos)
                                : whence == 2 ? static_cast<std::int64_t>(window_->size)
                                              : -1;
    if (origin < 0 || origin + offset < 0) return imageFailure(FileError::InvalidArgument);
    window_->pos = static_cast<std::uint64_t>(origin + offset);
    return window_->pos;
}

std::expected<PathInfo, FileFailure> File::info() const {
    auto info = infoNative();
    if (!info || !window_) return info;
    // The image's times stand for every file in it.
    info->is_dir = false;
    info->size = window_->size;
    return info;
}

std::expected<PathInfo, FileFailure> statPath(const std::filesystem::path& path) {
    const std::optional<detail::ImageHit> hit = detail::findInImage(path);
    if (!hit) return detail::statPathNative(path);
    if (hit->node == nullptr) return imageFailure(FileError::NotFound);
    auto info = detail::statPathNative(hit->image);
    if (!info) return info;
    info->is_dir = hit->node->is_dir;
    info->size = hit->node->is_dir ? 0 : hit->node->size;
    return info;
}

PathKind pathKind(const std::filesystem::path& path) {
    const auto info = statPath(path);
    if (!info) return PathKind::Missing;
    return info->is_dir ? PathKind::Directory : PathKind::File;
}

std::expected<std::vector<DirectoryEntry>, FileFailure> listDirectory(const std::filesystem::path& path) {
    std::vector<DirectoryEntry> entries;
    if (const std::optional<detail::ImageHit> hit = detail::findInImage(path)) {
        if (hit->node == nullptr) return imageFailure(FileError::NotFound);
        if (!hit->node->is_dir) return imageFailure(FileError::NotDirectory);
        for (const auto& [name, is_dir] : hit->node->children) entries.push_back({name, is_dir});
        return entries;
    }
    std::error_code ec;
    std::filesystem::directory_iterator it(path, std::filesystem::directory_options::skip_permission_denied, ec);
    for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec)) {
        const std::u8string name = it->path().filename().u8string();
        std::error_code type_ec;
        entries.push_back(
                {std::string(reinterpret_cast<const char*>(name.data()), name.size()), it->is_directory(type_ec)});
    }
    if (ec) {
        const FileError kind = ec == std::errc::no_such_file_or_directory ? FileError::NotFound
                               : ec == std::errc::not_a_directory         ? FileError::NotDirectory
                                                                          : FileError::Other;
        return std::unexpected(FileFailure{kind, ec.value()});
    }
    return entries;
}

std::expected<std::vector<std::uint8_t>, FileFailure> readFileRange(const std::filesystem::path& path,
                                                                    std::uint64_t offset, std::uint64_t size) {
    auto file = File::open(path, true, false, OpenMode::OpenExisting);
    if (!file) return std::unexpected(file.error());
    if (auto sought = file->seek(static_cast<std::int64_t>(offset), 0); !sought) {
        return std::unexpected(sought.error());
    }
    std::vector<std::uint8_t> data;
    while (data.size() < size) {
        const std::size_t old = data.size();
        data.resize(static_cast<std::size_t>(std::min<std::uint64_t>(size, old + kMaxTransferBytes)));
        const auto got = file->read(data.data() + old, data.size() - old);
        if (!got) return std::unexpected(got.error());
        data.resize(old + static_cast<std::size_t>(*got));
        if (*got == 0) break;
    }
    return data;
}

std::expected<std::vector<std::uint8_t>, FileFailure> readFile(const std::filesystem::path& path) {
    const auto info = statPath(path);
    if (!info) return std::unexpected(info.error());
    if (info->is_dir) return std::unexpected(FileFailure{FileError::AccessDenied, 0});
    return readFileRange(path, 0, info->size);
}

}  // namespace tox2::host
