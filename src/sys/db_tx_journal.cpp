#include "db_tx_journal.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <utility>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace aiml::db_tx {
namespace {

// Stable little-endian format, no native struct padding or serialized pointers.
// Header: magic(8), version(4), payload length(4), decision ID(8), count(4),
//         header CRC32(4). Body: operations; then CRC32(header + payload)(4).
constexpr std::array<uint8_t, 8> magic = {'A','I','M','L','T','X','W','L'};
constexpr uint32_t version = 1;
constexpr size_t header_size = 32;
constexpr size_t trailer_size = 4;
constexpr size_t operation_header_size = 13;
constexpr const char* filename = ".aiondb_transactions.wal";

void put(std::vector<uint8_t>& out, uint64_t number, size_t width) {
    for (size_t i = 0; i < width; ++i) {
        out.push_back(static_cast<uint8_t>(number >> (8U * i)));
    }
}

uint64_t get(const uint8_t* src, size_t width) {
    uint64_t number = 0;
    for (size_t i = 0; i < width; ++i) {
        number |= static_cast<uint64_t>(src[i]) << (8U * i);
    }
    return number;
}

uint32_t crc32(const uint8_t* src, size_t size) {
    uint32_t crc = 0xffffffffU;
    for (size_t i = 0; i < size; ++i) {
        crc ^= src[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xedb88320U : 0U);
        }
    }
    return ~crc;
}

bool valid(const Operation& op) {
    return (op.mutation == Mutation::set || op.mutation == Mutation::erase)
        && !op.store.empty() && op.store.find('\0') == std::string::npos
        && op.key.find('\0') == std::string::npos
        && (op.mutation != Mutation::erase || op.value.empty());
}

bool encode(const Decision& decision, std::vector<uint8_t>& frame) {
    if (decision.id == 0 || decision.operations.empty()
        || decision.operations.size() > Journal::max_operations) { return false; }
    size_t size = 0;
    for (const auto& op : decision.operations) {
        if (!valid(op) || op.store.size() > Journal::max_payload
            || op.key.size() > Journal::max_payload
            || op.value.size() > Journal::max_payload) { return false; }
        const size_t op_size = operation_header_size + op.store.size()
                             + op.key.size() + op.value.size();
        if (op_size > Journal::max_payload - size) { return false; }
        size += op_size;
    }
    frame.reserve(header_size + size + trailer_size);
    frame.insert(frame.end(), magic.begin(), magic.end());
    put(frame, version, 4);
    put(frame, size, 4);
    put(frame, decision.id, 8);
    put(frame, decision.operations.size(), 4);
    put(frame, crc32(frame.data(), frame.size()), 4);
    for (const auto& op : decision.operations) {
        put(frame, static_cast<uint8_t>(op.mutation), 1);
        put(frame, op.store.size(), 4);
        put(frame, op.key.size(), 4);
        put(frame, op.value.size(), 4);
        frame.insert(frame.end(), op.store.begin(), op.store.end());
        frame.insert(frame.end(), op.key.begin(), op.key.end());
        frame.insert(frame.end(), op.value.begin(), op.value.end());
    }
    put(frame, crc32(frame.data(), frame.size()), trailer_size);
    return true;
}

bool decode(const std::vector<uint8_t>& frame, Decision& decision) {
    const size_t end = frame.size() - trailer_size;
    if (crc32(frame.data(), end) != get(frame.data() + end, trailer_size)) { return false; }
    const auto count = static_cast<uint32_t>(get(frame.data() + 24, 4));
    if (count > (end - header_size) / operation_header_size) { return false; }
    size_t pos = header_size;
    decision.id = get(frame.data() + 16, 8);
    decision.operations.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (end - pos < operation_header_size) { return false; }
        const auto mutation = static_cast<Mutation>(frame[pos]);
        const size_t sl = get(frame.data() + pos + 1, 4);
        const size_t kl = get(frame.data() + pos + 5, 4);
        const size_t vl = get(frame.data() + pos + 9, 4);
        pos += operation_header_size;
        if (sl > end - pos) { return false; }
        std::string store(frame.begin() + pos, frame.begin() + pos + sl);
        pos += sl;
        if (kl > end - pos) { return false; }
        std::string key(frame.begin() + pos, frame.begin() + pos + kl);
        pos += kl;
        if (vl > end - pos) { return false; }
        std::vector<uint8_t> value(frame.begin() + pos, frame.begin() + pos + vl);
        pos += vl;
        Operation op{mutation, std::move(store), std::move(key), std::move(value)};
        if (!valid(op)) { return false; }
        decision.operations.push_back(std::move(op));
    }
    return pos == end;
}

bool read_all(int fd, uint8_t* dst, size_t size, off_t offset) {
    while (size != 0) {
        const auto got = pread(fd, dst, size, offset);
        if (got < 0 && errno == EINTR) { continue; }
        if (got <= 0) { return false; }
        dst += got;
        size -= static_cast<size_t>(got);
        offset += got;
    }
    return true;
}

bool write_all(int fd, const uint8_t* src, size_t size) {
    while (size != 0) {
        const auto wrote = write(fd, src, size);
        if (wrote < 0 && errno == EINTR) { continue; }
        if (wrote <= 0) { return false; }
        src += wrote;
        size -= static_cast<size_t>(wrote);
    }
    return true;
}

bool sync_fd(int fd) {
    int result = 0;
    do { result = fsync(fd); } while (result < 0 && errno == EINTR);
    return result == 0;
}

}  // namespace

Journal::~Journal() {
    if (fd_ >= 0) { static_cast<void>(close(fd_)); }
}

bool Journal::fail(const char* reason) {
    ready_ = false;
    error_ = reason;
    return false;
}

bool Journal::recover(const std::string& root,
                      const std::function<bool(const Decision&)>& visitor) {
    if (fd_ >= 0) { return fail("journal already opened"); }
    const int dir = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) { return fail("cannot open journal directory"); }
    fd_ = openat(dir, filename, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd_ < 0) {
        static_cast<void>(close(dir));
        return fail("cannot open decision journal");
    }
    const bool locked = flock(fd_, LOCK_EX | LOCK_NB) == 0;
    // Flush the parent directory before any commit may be acknowledged,
    // including the case where a previous process created the file then crashed.
    const bool synced = locked && sync_fd(dir);
    static_cast<void>(close(dir));
    if (!locked) { return fail("decision journal already in use"); }
    if (!synced) { return fail("cannot sync journal directory"); }
    struct stat status {};
    if (fstat(fd_, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) {
        return fail("invalid journal file");
    }
    // A previous process may have written a complete but unacknowledged
    // decision. Make the file durable BEFORE any recovery visitor can apply it.
    if (!sync_fd(fd_)) { return fail("cannot sync journal before recovery"); }
    off_t offset = 0;
    while (offset < status.st_size) {
        const auto remaining = static_cast<uint64_t>(status.st_size - offset);
        if (remaining < header_size) {
            // A torn final header must still have the expected magic prefix.
            std::array<uint8_t, header_size> tail{};
            if (!read_all(fd_, tail.data(), static_cast<size_t>(remaining), offset)
                || !std::equal(tail.begin(), tail.begin() + std::min<uint64_t>(remaining, magic.size()),
                               magic.begin())) { return fail("corrupt final header"); }
            break;
        }
        std::array<uint8_t, header_size> header{};
        if (!read_all(fd_, header.data(), header.size(), offset)) {
            return fail("cannot read journal header");
        }
        const auto payload = static_cast<uint32_t>(get(header.data() + 12, 4));
        const auto count = static_cast<uint32_t>(get(header.data() + 24, 4));
        if (!std::equal(magic.begin(), magic.end(), header.begin())
            || get(header.data() + 8, 4) != version
            || crc32(header.data(), 28) != get(header.data() + 28, 4)
            || get(header.data() + 16, 8) != next_id_
            || next_id_ == std::numeric_limits<uint64_t>::max()
            || payload > max_payload || count == 0 || count > max_operations
            || count > payload / operation_header_size) {
            return fail("invalid journal header or non-contiguous ID");
        }
        const size_t frame_size = header_size + payload + trailer_size;
        if (remaining < frame_size) { break; }  // only an incomplete final frame
        std::vector<uint8_t> frame(frame_size);
        if (!read_all(fd_, frame.data(), frame.size(), offset)) {
            return fail("cannot read journal frame");
        }
        Decision decision;
        if (!decode(frame, decision)) { return fail("invalid journal frame or checksum"); }
        if (!visitor(decision)) { return fail("recovery visitor rejected decision"); }
        ++next_id_;
        offset += static_cast<off_t>(frame_size);
    }
    // Never truncate a fully present bad-checksum frame. Only truncate a
    // demonstrably incomplete final frame after scanning all prior decisions.
    if (offset != status.st_size && ftruncate(fd_, offset) != 0) {
        return fail("cannot discard torn journal tail");
    }
    // Persist any truncation. Complete frames are decisions on recovery,
    // including complete frames that were never acknowledged by a prior writer.
    if (!sync_fd(fd_)) { return fail("cannot sync recovered journal"); }
    ready_ = true;
    return true;
}

AppendResult Journal::append(const Decision& decision) {
    if (!ready_) { return AppendResult::indeterminate; }
    if (decision.id != next_id_ || next_id_ == std::numeric_limits<uint64_t>::max()) {
        error_ = "unexpected decision ID";
        return AppendResult::rejected;
    }
    std::vector<uint8_t> frame;
    if (!encode(decision, frame)) {
        error_ = "invalid or oversized decision";
        return AppendResult::rejected;
    }
    if (!write_all(fd_, frame.data(), frame.size()) || !sync_fd(fd_)) {
        // A complete write may have reached stable storage despite an error.
        // Freeze the writer. Recovery determines the decision; never assume abort.
        fail("decision write or fsync failed; recovery required");
        return AppendResult::indeterminate;
    }
    ++next_id_;
    error_.clear();
    return AppendResult::committed;
}

}  // namespace aiml::db_tx
