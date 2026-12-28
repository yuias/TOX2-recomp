#include "core/disc_image.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string_view>
#include <unordered_map>

#include "core/host_file.h"

namespace tox2::host {
namespace {

constexpr std::uint64_t kSector = 2048;
// Bounds that keep a damaged image from allocating gigabytes; real PS3 folders are a few sectors.
constexpr std::uint32_t kMaxDirBytes = 64u << 20;
constexpr std::size_t kMaxEntries = 1u << 20;
constexpr int kMaxDepth = 32;
constexpr std::uint8_t kFlagDir = 0x02;
constexpr std::uint8_t kFlagMultiExtent = 0x80;

struct Index {
    std::filesystem::path image;
    std::string key;                                           // the image path in the form keyOf() compares
    std::unordered_map<std::string, detail::ImageNode> nodes;  // by lower-case path below the image, "" for the root
};

// Mounted before the guest runs and only read afterwards.
std::unique_ptr<const Index> g_index;

char lowerAscii(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// A host path as a lower-case UTF-8 string with '/' separators and no trailing separator, for prefix comparison.
std::string keyOf(const std::filesystem::path& path) {
    const std::u8string text = path.lexically_normal().generic_u8string();
    std::string key(reinterpret_cast<const char*>(text.data()), text.size());
    for (char& c : key) c = c == '\\' ? '/' : lowerAscii(c);
    while (key.size() > 1 && key.back() == '/') key.pop_back();
    return key;
}

struct Record {
    std::uint32_t lba = 0;
    std::uint32_t size = 0;
    std::uint8_t flags = 0;
    std::string_view name;
};

std::uint32_t le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}

// One directory record at the start of `data`; nullopt when it is damaged.
std::optional<std::pair<Record, std::size_t>> parseRecord(const std::uint8_t* data, std::size_t available) {
    if (available < 34) return std::nullopt;
    const std::size_t length = data[0];
    const std::size_t name_length = data[32];
    if (length < 34 || length > available || 33 + name_length > length) return std::nullopt;
    Record record;
    record.lba = le32(data + 2);
    record.size = le32(data + 10);
    record.flags = data[25];
    record.name = std::string_view(reinterpret_cast<const char*>(data + 33), name_length);
    return std::pair{record, length};
}

void appendUtf8(std::string& out, std::uint32_t code) {
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (code >> 18));
        out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

// The file name of a record: UCS-2 big endian for Joliet, else plain; the ";1" version and a trailing '.' are
// dropped. nullopt for a name that could not be a file name on the host.
std::optional<std::string> decodeName(std::string_view raw, bool joliet) {
    std::string name;
    if (joliet) {
        if (raw.size() % 2 != 0) return std::nullopt;
        for (std::size_t i = 0; i < raw.size(); i += 2) {
            std::uint32_t unit = static_cast<std::uint8_t>(raw[i]) << 8 | static_cast<std::uint8_t>(raw[i + 1]);
            if (unit >= 0xD800 && unit < 0xDC00 && i + 3 < raw.size()) {
                const std::uint32_t low =
                        static_cast<std::uint8_t>(raw[i + 2]) << 8 | static_cast<std::uint8_t>(raw[i + 3]);
                if (low >= 0xDC00 && low < 0xE000) {
                    unit = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
                    i += 2;
                }
            }
            appendUtf8(name, unit);
        }
    } else {
        name.assign(raw);
    }
    if (const std::size_t semicolon = name.find(';'); semicolon != std::string::npos) name.resize(semicolon);
    if (!name.empty() && name.back() == '.') name.pop_back();
    if (name.empty() || name == "." || name == "..") return std::nullopt;
    for (const char c : name) {
        if (static_cast<unsigned char>(c) < 0x20 || std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos) {
            return std::nullopt;
        }
    }
    return name;
}

class Reader {
public:
    explicit Reader(File file) : file_(std::move(file)) {}

    bool readAt(std::uint64_t offset, std::uint8_t* data, std::uint64_t size) {
        if (!file_.seek(static_cast<std::int64_t>(offset), 0)) return false;
        while (size > 0) {
            const auto got = file_.read(data, size);
            if (!got || *got == 0) return false;
            data += *got;
            size -= *got;
        }
        return true;
    }

private:
    File file_;
};

// The root directory record, preferring the Joliet one, whose names keep their case and length.
std::expected<std::pair<Record, bool>, std::string> findRoot(Reader& reader) {
    std::optional<Record> primary;
    std::vector<std::uint8_t> sector(kSector);
    for (std::uint64_t lba = 16; lba < 16 + 64; ++lba) {
        if (!reader.readAt(lba * kSector, sector.data(), kSector)) break;
        if (std::memcmp(sector.data() + 1, "CD001", 5) != 0 || sector[0] == 255) break;
        const auto parsed = parseRecord(sector.data() + 156, 34);
        if (!parsed) continue;
        if (sector[0] == 1 && !primary) {
            primary = parsed->first;
        } else if (sector[0] == 2 && sector[88] == '%' && sector[89] == '/' &&
                   (sector[90] == '@' || sector[90] == 'C' || sector[90] == 'E')) {
            return std::pair{parsed->first, true};
        }
    }
    if (!primary) return std::unexpected("not an ISO 9660 disc image");
    return std::pair{*primary, false};
}

struct Walker {
    Reader& reader;
    Index& index;
    bool joliet;

    std::expected<void, std::string> walk(const Record& dir, const std::string& key, int depth) {
        if (depth > kMaxDepth) return std::unexpected("folders nested too deep");
        if (dir.size > kMaxDirBytes) return std::unexpected("a folder is too large");
        std::vector<std::uint8_t> data(dir.size);
        if (!reader.readAt(static_cast<std::uint64_t>(dir.lba) * kSector, data.data(), data.size())) {
            return std::unexpected("cannot read a folder");
        }
        index.nodes[key].is_dir = true;
        std::string pending;  // key of a multi-extent file whose last part is still to come
        for (std::size_t pos = 0; pos < data.size();) {
            if (data[pos] == 0) {
                // Records do not cross sectors; the rest of this sector is padding.
                pos = (pos / kSector + 1) * kSector;
                continue;
            }
            const auto parsed = parseRecord(data.data() + pos, data.size() - pos);
            if (!parsed) return std::unexpected("damaged folder record");
            const auto& [record, length] = *parsed;
            pos += length;
            if (record.name.size() == 1 && (record.name[0] == 0 || record.name[0] == 1)) continue;
            const std::optional<std::string> name = decodeName(record.name, joliet);
            if (!name) return std::unexpected("unusable file name in the image");
            std::string child_key = key.empty() ? std::string() : key + "/";
            for (const char c : *name) child_key += lowerAscii(c);
            if (index.nodes.size() > kMaxEntries) return std::unexpected("too many files");
            const bool is_dir = (record.flags & kFlagDir) != 0;
            if (is_dir) {
                index.nodes[key].children.emplace_back(*name, true);
                if (auto done = walk(record, child_key, depth + 1); !done) return done;
                continue;
            }
            detail::ImageNode& file = index.nodes[child_key];
            if (pending != child_key) {
                if (!pending.empty()) return std::unexpected("a file's last part is missing");
                if (!file.extents.empty()) return std::unexpected("a file name is used twice");
                index.nodes[key].children.emplace_back(*name, false);
            }
            file.extents.push_back({static_cast<std::uint64_t>(record.lba) * kSector, record.size});
            file.size += record.size;
            pending = (record.flags & kFlagMultiExtent) != 0 ? child_key : std::string();
        }
        if (!pending.empty()) return std::unexpected("a file's last part is missing");
        return {};
    }
};

}  // namespace

bool isDiscImagePath(const std::filesystem::path& path) { return keyOf(path.extension()) == ".iso"; }

std::expected<void, std::string> mountDiscImage(const std::filesystem::path& image) {
    auto file = File::open(image, true, false, OpenMode::OpenExisting);
    if (!file) return std::unexpected("cannot open the disc image");
    Reader reader(std::move(*file));
    const auto root = findRoot(reader);
    if (!root) return std::unexpected(root.error());
    auto index = std::make_unique<Index>();
    index->image = image;
    index->key = keyOf(image);
    Walker walker{reader, *index, root->second};
    if (auto walked = walker.walk(root->first, std::string(), 0); !walked) return std::unexpected(walked.error());
    g_index = std::move(index);
    return {};
}

void unmountDiscImage() { g_index.reset(); }

std::optional<detail::ImageHit> detail::findInImage(const std::filesystem::path& host) {
    const Index* index = g_index.get();
    if (index == nullptr || host.empty()) return std::nullopt;
    const std::string key = keyOf(host);
    std::string_view rest;
    if (key == index->key) {
        rest = {};
    } else if (key.size() > index->key.size() && key.starts_with(index->key) && key[index->key.size()] == '/') {
        rest = std::string_view(key).substr(index->key.size() + 1);
    } else {
        return std::nullopt;
    }
    const auto it = index->nodes.find(std::string(rest));
    return ImageHit{it == index->nodes.end() ? nullptr : &it->second, index->image};
}

}  // namespace tox2::host
