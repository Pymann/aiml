// compress.untar / compress.unar (spec/33_2 §3.7a): extract any tar (plain, gzip,
// xz, zstd — by magic) and ar archives, safely.
//
// Safety: every path is split into components and walked from the target
// directory with openat(O_NOFOLLOW): a ".." component, an absolute path or a
// path through a symbolic link is refused, so nothing is written outside
// `dst_dir`, whatever the archive says.

#include <array>
#include "untar_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt

#include <fcntl.h>
#include <lzma.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

enum Rc : int32_t { kOk = 0, kArgs = -1, kOpen = -2, kCorrupt = -3, kUnsafe = -4, kWrite = -5 };

/* ── decompressing input stream ───────────────────────────────────────── */

class Input {
public:
    Input() = default;
    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;
    Input(Input&&) = delete;
    Input& operator=(Input&&) = delete;
    virtual ~Input() = default;
    // Up to n bytes into buf; 0 = end, -1 = error.
    virtual intptr_t read(unsigned char* buf, size_t n) = 0;

    // Exactly n bytes; false = end or error first.
    bool read_full(unsigned char* buf, size_t n) {
        size_t got = 0;
        while (got < n) {
            const intptr_t r = read(&buf[got], n - got);
            if (r <= 0) { return false; }
            got += static_cast<size_t>(r);
        }
        return true;
    }
    bool skip(uint64_t n) {
        std::array<unsigned char, 65536> tmp{};
        while (n > 0) {
            const size_t want = n < sizeof(tmp) ? static_cast<size_t>(n) : sizeof(tmp);
            if (!read_full(tmp.data(), want)) { return false; }
            n -= want;
        }
        return true;
    }
};

// The raw file with the first bytes already peeked.
class FileInput : public Input {
public:
    FileInput(const FileInput&) = delete;
    FileInput& operator=(const FileInput&) = delete;
    FileInput(FileInput&&) = delete;
    FileInput& operator=(FileInput&&) = delete;
    explicit FileInput(FILE* f) : f_(f) {}
    ~FileInput() override { if (f_ != nullptr) { static_cast<void>(aiml::rt::file_close(f_)); } }
    intptr_t read(unsigned char* buf, size_t n) override {
        size_t got = aiml::rt::file_read(buf, 1, n, f_);
        if (got == 0) {
            if (aiml::rt::file_error(f_) != 0) { return -1; }
        }
        return static_cast<long>(got);
    }
private:
    FILE* f_;
};

// A decoder fed from a raw input in 64 KiB blocks.
class Decoder : public Input {
public:
    explicit Decoder(std::unique_ptr<Input> raw) : raw_(std::move(raw)), in_(1U << 16) {}
protected:
    // Refill in_ when empty; false at the end of the raw input.
    bool refill() {
        if (pos_ < len_) { return true; }
        const intptr_t r = raw_->read(in_.data(), in_.size());
        if (r <= 0) { eof_ = true; return false; }
        pos_ = 0;
        len_ = static_cast<size_t>(r);
        return true;
    }
    std::unique_ptr<Input> raw_;
    std::vector<unsigned char> in_;
    size_t pos_ = 0;
    size_t len_ = 0;
    bool eof_ = false;
};

class GzipInput : public Decoder {
public:
    GzipInput(const GzipInput&) = delete;
    GzipInput& operator=(const GzipInput&) = delete;
    GzipInput(GzipInput&&) = delete;
    GzipInput& operator=(GzipInput&&) = delete;
    explicit GzipInput(std::unique_ptr<Input> raw) : Decoder(std::move(raw)) {
        aiml::rt::mem_fill(&z_, 0, sizeof(z_));
        ok_ = inflateInit2(&z_, 16 + MAX_WBITS) == Z_OK;
    }
    ~GzipInput() override { static_cast<void>(inflateEnd(&z_)); }
    intptr_t read(unsigned char* buf, size_t n) override {
        if (!ok_) { return -1; }
        z_.next_out = buf;
        z_.avail_out = static_cast<uInt>(n);
        while (z_.avail_out == n) {
            if (done_) { return 0; }
            if (pos_ >= len_) {
                if (!refill()) { return -1; } // truncated
            }
            z_.next_in = &in_.data()[pos_];
            z_.avail_in = static_cast<uInt>((len_ - pos_));
            int32_t rc = inflate(&z_, Z_NO_FLUSH);
            pos_ = len_ - z_.avail_in;
            if (rc == Z_STREAM_END) {
                // another gzip member may follow (concatenated gzip)
                bool more = pos_ < len_;
                if (!more) { more = refill(); }
                if (more) {
                    if (inflateReset(&z_) != Z_OK) { return -1; }
                }
                else { done_ = true; }
            } else if (rc != Z_OK && rc != Z_BUF_ERROR) {
                return -1;
            } else {
                // No other case.
            }
        }
        return static_cast<long>((n - z_.avail_out));
    }
private:
    z_stream z_;
    bool ok_ = false;
    bool done_ = false;
};

class XzInput : public Decoder {
public:
    XzInput(const XzInput&) = delete;
    XzInput& operator=(const XzInput&) = delete;
    XzInput(XzInput&&) = delete;
    XzInput& operator=(XzInput&&) = delete;
    explicit XzInput(std::unique_ptr<Input> raw) : Decoder(std::move(raw)) {
        ok_ = lzma_stream_decoder(&s_, UINT64_MAX, LZMA_CONCATENATED) == LZMA_OK;
    }
    ~XzInput() override { lzma_end(&s_); }
    intptr_t read(unsigned char* buf, size_t n) override {
        if (!ok_) { return -1; }
        s_.next_out = buf;
        s_.avail_out = n;
        while (s_.avail_out == n) {
            if (done_) { return 0; }
            lzma_action action = LZMA_RUN;
            if (pos_ >= len_) {
                if (!refill()) { action = LZMA_FINISH; }
            }
            s_.next_in = &in_.data()[pos_];
            s_.avail_in = action == LZMA_FINISH ? 0 : len_ - pos_;
            lzma_ret rc = lzma_code(&s_, action);
            pos_ = len_ - s_.avail_in;
            if (rc == LZMA_STREAM_END) { done_ = true; }
            else if (rc != LZMA_OK) { return -1; }
            else if (action == LZMA_FINISH && s_.avail_out == n) { return -1; } else {
                // No other case.
            }   // truncated
        }
        return static_cast<long>((n - s_.avail_out));
    }
private:
    lzma_stream s_ = LZMA_STREAM_INIT;
    bool ok_ = false;
    bool done_ = false;
};

class ZstdInput : public Decoder {
public:
    ZstdInput(const ZstdInput&) = delete;
    ZstdInput& operator=(const ZstdInput&) = delete;
    ZstdInput(ZstdInput&&) = delete;
    ZstdInput& operator=(ZstdInput&&) = delete;
    explicit ZstdInput(std::unique_ptr<Input> raw) : Decoder(std::move(raw)), d_(ZSTD_createDStream()) {
        if (d_ != nullptr) { static_cast<void>(ZSTD_initDStream(d_)); }
    }
    ~ZstdInput() override { if (d_ != nullptr) { static_cast<void>(ZSTD_freeDStream(d_)); } }
    intptr_t read(unsigned char* buf, size_t n) override {
        if (d_ == nullptr) { return -1; }
        ZSTD_outBuffer out = {buf, n, 0};
        while (out.pos == 0) {
            if (pos_ >= len_) {
                if (!refill()) { return last_ == 0 ? 0 : -1; } // mid-frame end = truncated
            }
            ZSTD_inBuffer in = {&in_.data()[pos_], len_ - pos_, 0};
            last_ = ZSTD_decompressStream(d_, &out, &in);
            pos_ += in.pos;
            if (ZSTD_isError(last_) != 0) { return -1; }
        }
        return static_cast<long>(out.pos);
    }
private:
    ZSTD_DStream* d_;
    size_t last_ = 0;
};

// The same bytes, with `head` (already read for the magic check) in front.
class Rewound : public Input {
public:
    Rewound(std::unique_ptr<Input> rest, const unsigned char* head, size_t n)
        : rest_(std::move(rest)), head_(head, &head[n]) {}
    intptr_t read(unsigned char* buf, size_t n) override {
        if (at_ < head_.size()) {
            size_t k = std::min(n, head_.size() - at_);
            aiml::rt::mem_copy(buf, &head_.data()[at_], k);
            at_ += k;
            return static_cast<long>(k);
        }
        return rest_->read(buf, n);
    }
private:
    std::unique_ptr<Input> rest_;
    std::vector<unsigned char> head_;
    size_t at_ = 0;
};

std::unique_ptr<Input> open_any(const char* path) {
    FILE* const f = aiml::rt::file_open(path, "rbe");
    if (f == nullptr) { return nullptr; }
    std::unique_ptr<Input> raw = std::make_unique<FileInput>(f);
    std::array<unsigned char, 6> magic = {0};
    const intptr_t n = raw->read(magic.data(), sizeof(magic));
    if (n < 0) { return nullptr; }
    std::unique_ptr<Input> file = std::make_unique<Rewound>(std::move(raw), magic.data(), static_cast<size_t>(n));
    if (n >= 2 && magic[0] == 0x1f && magic[1] == 0x8b) { return std::make_unique<GzipInput>(std::move(file)); }
    if (n >= 6 && aiml::rt::mem_compare(magic.data(), "\xFD" "7zXZ\0", 6) == 0) { return std::make_unique<XzInput>(std::move(file)); }
    if (n >= 4 && magic[0] == 0x28 && magic[1] == 0xB5 && magic[2] == 0x2F && magic[3] == 0xFD) {
        return std::make_unique<ZstdInput>(std::move(file));
    }
    return file;
}

/* ── safe paths below the target directory ───────────────────────────── */

// "a/./b/" → {"a","b"}; false for an absolute path or a ".." component.
bool components(const std::string& path, std::vector<std::string>& out) {
    out.clear();
    if (path.empty() || path[0] == '/') { return false; }
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part == "..") { return false; }
        if (!part.empty() && part != ".") { out.push_back(part); }
        if (slash == std::string::npos) { break; }
        start = slash + 1;
    }
    return true;
}

// The directory holding the last component, opened without following links
// (missing directories are created).  -1 = unsafe or not creatable.
int32_t open_parent(int32_t root, const std::vector<std::string>& parts) {
    int32_t fd = dup(root);
    for (size_t i = 0; fd >= 0 && i + 1 < parts.size(); ++i) {
        int32_t next = openat(fd, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        bool created = false;
        if (next < 0 && aiml::rt::last_error() == ENOENT) {
            created = mkdirat(fd, parts[i].c_str(), (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH)) == 0;
        }
        if (created) {
            next = openat(fd, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        static_cast<void>(close(fd));
        fd = next;                    // ELOOP / ENOTDIR (a link or a file in the way) → -1
    }
    return fd;
}

// Whatever is at parent/leaf goes, unless it is a directory we keep.
void clear_slot(int32_t parent, const char* leaf) {
    struct stat st;
    if (fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISDIR(st.st_mode)) {
        // A failed unlink shows up in the exclusive create (symlinkat, linkat, O_EXCL) that follows.
        static_cast<void>(unlinkat(parent, leaf, 0));
    }
}

uint64_t number(const unsigned char* field, size_t len) {
    if ((field[0] & 0x80) != 0) {                                   // base-256 (GNU, star)
        uint64_t v = field[0] & 0x3f;
        for (size_t i = 1; i < len; ++i) { v = (v << 8) | field[i]; }
        return v;
    }
    uint64_t v = 0;
    size_t i = 0;
    while (i < len && (field[i] == ' ' || field[i] == 0)) { ++i; }
    for (; i < len && field[i] >= '0' && field[i] <= '7'; ++i) { v = v * 8 + (static_cast<uint64_t>(field[i]) - static_cast<uint64_t>('0')); }
    return v;
}

std::string text(const unsigned char* field, size_t len) {
    size_t n = 0;
    while (n < len && field[n] != 0) { ++n; }
    return std::string(reinterpret_cast<const char*>(field), n);
}

bool checksum_ok(const unsigned char* h) {
    const uint64_t want = number(&h[148], 8);
    uint64_t sum = 0;
    for (int32_t i = 0; i < 512; ++i) { sum += (i >= 148 && i < 156) ? ' ' : h[i]; }
    return sum == want;
}

// pax records "len key=value\n" → path / linkpath / size
void pax_records(const std::string& data, std::string& path, std::string& link, uint64_t& size, bool& has_size) {
    size_t at = 0;
    while (at < data.size()) {
        const size_t space = data.find(' ', at);
        if (space == std::string::npos) { break; }
        const size_t len = static_cast<size_t>(aiml::rt::text_to_ulong_long(&data.c_str()[at], nullptr, 10));
        if (len == 0 || at + len > data.size()) { break; }
        std::string rec = data.substr(space + 1, at + len - space - 2);   // without the "\n"
        const size_t eq = rec.find('=');
        if (eq != std::string::npos) {
            std::string key = rec.substr(0, eq);
            std::string value = rec.substr(eq + 1);
            if (key == "path") { path = value; }
            else if (key == "linkpath") { link = value; }
            else if (key == "size") { size = aiml::rt::text_to_ulong_long(value.c_str(), nullptr, 10); has_size = true; } else {
                // No other case.
            }
        }
        at += len;
    }
}

struct DirTimes { std::string path; mode_t mode; struct timespec mtime; };

class Extractor {
public:
    Extractor(Input& in, int root) : in_(in), root_(root) {}

    int32_t run() {
        std::array<unsigned char, 512> h{};
        int32_t zeros = 0;
        while (true) {
            if (!in_.read_full(h.data(), 512)) { return zeros > 0 || seen_ ? finish() : kCorrupt; }
            bool empty = true;
            for (int32_t i = 0; i < 512 && empty; ++i) { empty = h[i] == 0; }
            if (empty) { if (++zeros == 2) { return finish(); } continue; }
            zeros = 0;
            if (!checksum_ok(h.data())) { return kCorrupt; }
            seen_ = true;
            const int32_t rc = entry(h.data());
            if (rc != kOk) { return rc; }
        }
    }

private:
    Input& in_;
    int32_t root_;
    bool seen_ = false;
    std::string long_name_;
    std::string long_link_;
    std::string pax_path_;
    std::string pax_link_;
    uint64_t pax_size_ = 0;
    bool pax_has_size_ = false;
    std::vector<DirTimes> dirs_;

    bool read_data(uint64_t size, std::string& out) {
        if (size > (64U << 20)) { return false; }             // a header record, not file data
        out.resize(static_cast<size_t>(size));
        if (size != 0) {
            if (!in_.read_full(reinterpret_cast<unsigned char*>(&out[0]), static_cast<size_t>(size))) { return false; }
        }
        return in_.skip((512 - size % 512) % 512);
    }

    int32_t entry(const unsigned char* h) {
        const char type = static_cast<char>(h[156]);
        uint64_t size = number(&h[124], 12);
        if (type == 'L' || type == 'K' || type == 'x' || type == 'g') {
            std::string data;
            if (!read_data(size, data)) { return kCorrupt; }
            if (type == 'L') { long_name_ = text(reinterpret_cast<const unsigned char*>(data.data()), data.size()); }
            else if (type == 'K') { long_link_ = text(reinterpret_cast<const unsigned char*>(data.data()), data.size()); }
            else if (type == 'x') { pax_records(data, pax_path_, pax_link_, pax_size_, pax_has_size_); } else {
                // No other case.
            }
            return kOk;                                     // 'g' (global) is skipped
        }
        std::string name = text(h, 100);
        if (aiml::rt::mem_compare(&h[257], "ustar", 5) == 0) {
            std::string prefix = text(&h[345], 155);
            if (!prefix.empty()) { name = prefix + "/" + name; }
        }
        std::string link = text(&h[157], 100);
        if (!long_name_.empty()) { name = long_name_; }
        if (!long_link_.empty()) { link = long_link_; }
        if (!pax_path_.empty()) { name = pax_path_; }
        if (!pax_link_.empty()) { link = pax_link_; }
        if (pax_has_size_) { size = pax_size_; }
        long_name_.clear(); long_link_.clear(); pax_path_.clear(); pax_link_.clear();
        pax_has_size_ = false;

        const mode_t mode = static_cast<mode_t>((number(&h[100], 8) & (S_IRWXU | S_IRWXG | S_IRWXO)));
        struct timespec mtime = {static_cast<time_t>(number(&h[136], 12)), 0};
        const uint64_t padded = size + (512 - size % 512) % 512;

        std::vector<std::string> parts;
        if (!components(name, parts)) { return kUnsafe; }
        if (parts.empty()) { return in_.skip(padded) ? kOk : kCorrupt; }   // "./" itself
        const int32_t parent = open_parent(root_, parts);
        if (parent < 0) { return kUnsafe; }
        const char* const leaf = parts.back().c_str();
        int32_t rc = kOk;
        switch (type) {
            case '0': case '\0': case '7': rc = file(parent, leaf, size, padded, mode, mtime); break;
            case '5':
                if (mkdirat(parent, leaf, (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH)) != 0 && aiml::rt::last_error() != EEXIST) { rc = kWrite; }
                else {
                    struct stat st;
                    if (fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode)) { rc = kUnsafe; }
                    else { dirs_.push_back({name, mode, mtime}); }
                }
                if (rc == kOk) {
                    if (!in_.skip(padded)) { rc = kCorrupt; }
                }
                break;
            case '2':
                clear_slot(parent, leaf);
                if (symlinkat(link.c_str(), parent, leaf) != 0) { rc = kWrite; }
                else {
                    std::array<struct timespec, 2> times = {{{0, UTIME_OMIT}, mtime}};
                    static_cast<void>(utimensat(parent, leaf, times.data(), AT_SYMLINK_NOFOLLOW));   // best effort, as tar
                }
                if (rc == kOk) {
                    if (!in_.skip(padded)) { rc = kCorrupt; }
                }
                break;
            case '1': {
                std::vector<std::string> target;
                if (!components(link, target) || target.empty()) { rc = kUnsafe; break; }
                const int32_t tparent = open_parent(root_, target);
                if (tparent < 0) { rc = kUnsafe; break; }
                clear_slot(parent, leaf);
                if (linkat(tparent, target.back().c_str(), parent, leaf, 0) != 0) { rc = kWrite; }
                static_cast<void>(close(tparent));
                if (rc == kOk) {
                    if (!in_.skip(padded)) { rc = kCorrupt; }
                }
                break;
            }
            default:                                        // devices, FIFOs, unknown: skipped
                if (!in_.skip(padded)) { rc = kCorrupt; }
                break;
        }
        static_cast<void>(close(parent));
        return rc;
    }

    int32_t file(int32_t parent, const char* leaf, uint64_t size, uint64_t padded, mode_t mode, struct timespec mtime) {
        clear_slot(parent, leaf);
        const int32_t fd = openat(parent, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, (S_IRUSR | S_IWUSR));
        if (fd < 0) { return kWrite; }
        std::vector<unsigned char> buf(1U << 16);
        uint64_t left = size;
        int32_t rc = kOk;
        while (left > 0 && rc == kOk) {
            const size_t want = left < buf.size() ? static_cast<size_t>(left) : buf.size();
            if (!in_.read_full(buf.data(), want)) { rc = kCorrupt; break; }
            for (size_t off = 0; off < want;) {
                const ssize_t put = write(fd, &buf.data()[off], want - off);
                if (put <= 0) { rc = kWrite; break; }
                off += static_cast<size_t>(put);
            }
            left -= want;
        }
        if (rc == kOk) {
            // Mode and time are kept where the file system allows it, as tar does.
            static_cast<void>(fchmod(fd, mode));
            std::array<struct timespec, 2> times = {{{0, UTIME_OMIT}, mtime}};
            static_cast<void>(futimens(fd, times.data()));
        }
        if (close(fd) != 0 && rc == kOk) { rc = kWrite; }
        if (rc == kOk) {
            if (!in_.skip(padded - size)) { rc = kCorrupt; }
        }
        return rc;
    }

    // Directory modes and times last: a read-only directory would refuse its
    // own entries, and every entry written into it moves its mtime.
    int32_t finish() {
        for (auto it = dirs_.rbegin(); it != dirs_.rend(); ++it) {
            std::vector<std::string> parts;
            if (!components(it->path, parts) || parts.empty()) { continue; }
            const int32_t parent = open_parent(root_, parts);
            if (parent < 0) { continue; }
            std::array<struct timespec, 2> times = {{{0, UTIME_OMIT}, it->mtime}};
            static_cast<void>(utimensat(parent, parts.back().c_str(), times.data(), AT_SYMLINK_NOFOLLOW));
            static_cast<void>(fchmodat(parent, parts.back().c_str(), it->mode | S_IRWXU, 0));   // we keep access to it
            static_cast<void>(close(parent));
        }
        return kOk;
    }
};

int32_t open_target(const char* dst_dir) {
    std::string dir(dst_dir);
    for (size_t i = 1; i <= dir.size(); ++i) {                // mkdir -p
        if (i == dir.size() || dir[i] == '/') { static_cast<void>(mkdir(dir.substr(0, i).c_str(), (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH))); }   // open() below tells
    }
    return open(dst_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

}  // namespace

extern "C" int32_t aiml_compress_untar(const char* src, const char* dst_dir) {
    if (src == nullptr || dst_dir == nullptr || *src == 0 || *dst_dir == 0) { return kArgs; }
    std::unique_ptr<Input> in = open_any(src);
    if (!in) { return kOpen; }
    const int32_t root = open_target(dst_dir);
    if (root < 0) { return kWrite; }
    const int32_t rc = Extractor(*in, root).run();
    static_cast<void>(close(root));
    return rc;
}

extern "C" int32_t aiml_compress_unar(const char* src, const char* dst_dir) {
    if (src == nullptr || dst_dir == nullptr || *src == 0 || *dst_dir == 0) { return kArgs; }
    FILE* const f = aiml::rt::file_open(src, "rbe");
    if (f == nullptr) { return kOpen; }
    FileInput in(f);
    std::array<unsigned char, 8> magic{};
    if (!in.read_full(magic.data(), 8) || aiml::rt::mem_compare(magic.data(), "!<arch>\n", 8) != 0) { return kCorrupt; }
    const int32_t root = open_target(dst_dir);
    if (root < 0) { return kWrite; }
    std::string long_names;                                  // GNU "//" member
    int32_t rc = kOk;
    std::array<unsigned char, 60> h{};
    while (rc == kOk && in.read_full(h.data(), 60)) {
        if (h[58] != '`' || h[59] != '\n') { rc = kCorrupt; break; }
        const uint64_t size = aiml::rt::text_to_ulong_long(std::string(&reinterpret_cast<const char*>(h.data())[48], 10).c_str(), nullptr, 10);   // decimal
        std::string name = text(h.data(), 16);
        while (!name.empty() && name.back() == ' ') { name.pop_back(); }
        uint64_t body = size;
        if (name.rfind("#1/", 0) == 0) {                      // BSD: the name opens the data
            const size_t n = static_cast<size_t>(aiml::rt::text_to_ulong_long(&name.c_str()[3], nullptr, 10));
            std::string real(n, '\0');
            bool name_read = n <= body;
            if (name_read) { name_read = in.read_full(reinterpret_cast<unsigned char*>(&real[0]), n); }
            if (!name_read) { rc = kCorrupt; break; }
            body -= n;
            name = text(reinterpret_cast<const unsigned char*>(real.data()), n);
        } else if (name == "//") {                            // GNU long-name table
            long_names.assign(static_cast<size_t>(body), '\0');
            if (body != 0) {
                if (!in.read_full(reinterpret_cast<unsigned char*>(&long_names[0]), static_cast<size_t>(body))) { rc = kCorrupt; break; }
            }
            if (((size & 1) != 0)) {
                if (!in.skip(1)) { rc = kCorrupt; }
            }
            continue;
        } else if (name == "/" || name == "/SYM64/") {        // symbol tables
            if (!in.skip(size + (size & 1))) { rc = kCorrupt; }
            continue;
        } else if (name.size() > 1 && name[0] == '/') {      // GNU "/123" → long name
            const size_t at = static_cast<size_t>(aiml::rt::text_to_ulong_long(&name.c_str()[1], nullptr, 10));
            if (at >= long_names.size()) { rc = kCorrupt; break; }
            const size_t end = long_names.find('\n', at);
            name = long_names.substr(at, end == std::string::npos ? std::string::npos : end - at);
        } else {
            // No other case.
        }
        if (!name.empty() && name.back() == '/') { name.pop_back(); }   // GNU terminator
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) { rc = kUnsafe; break; }
        clear_slot(root, name.c_str());
        const int32_t fd = openat(root, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                        static_cast<mode_t>((aiml::rt::text_to_ulong_long(std::string(&reinterpret_cast<const char*>(h.data())[40], 8).c_str(), nullptr, 8) & (S_IRWXU | S_IRWXG | S_IRWXO))));
        if (fd < 0) { rc = kWrite; break; }
        std::vector<unsigned char> buf(1U << 16);
        uint64_t left = body;
        while (left > 0 && rc == kOk) {
            const size_t want = left < buf.size() ? static_cast<size_t>(left) : buf.size();
            if (!in.read_full(buf.data(), want)) { rc = kCorrupt; break; }
            if (write(fd, buf.data(), want) != static_cast<ssize_t>(want)) { rc = kWrite; }
            left -= want;
        }
        if (close(fd) != 0 && rc == kOk) { rc = kWrite; }
        if (rc == kOk && ((size & 1) != 0)) {
            if (!in.skip(1)) { rc = kCorrupt; }
        }
    }
    static_cast<void>(close(root));
    return rc;
}
