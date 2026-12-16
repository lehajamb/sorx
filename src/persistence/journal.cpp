#include "sorx/persistence/journal.hpp"

#include "sorx/support/crc32c.hpp"
#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <share.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace sorx::persistence {
namespace {

constexpr std::string_view journal_magic{"SORXJNL1"};
constexpr std::string_view batch_magic{"SORXBCH1"};
constexpr std::string_view commit_magic{"SORXCMT1"};
constexpr std::string_view checkpoint_magic{"SORXCKP1"};

constexpr std::size_t maximum_account_context_bytes = 4U * 1024U;
constexpr std::size_t maximum_record_payload_bytes = 64U * 1024U * 1024U;
constexpr std::size_t maximum_batch_bytes = 256U * 1024U * 1024U;
constexpr std::size_t maximum_checkpoint_payload_bytes = 256U * 1024U * 1024U;
constexpr std::uint32_t maximum_records_per_batch = 1'000'000U;

constexpr std::size_t journal_header_fixed_bytes =
    8U + 4U + 2U + 2U + 4U + 2U + 4U + route_critical_hash_size + 4U;
constexpr std::size_t batch_prefix_bytes = 8U + 4U + 2U + 2U + 8U + 4U + 4U;
constexpr std::size_t record_fixed_bytes = 4U + 2U + 2U + 8U + 8U + 8U + 4U + 4U;
constexpr std::size_t batch_commit_bytes = 8U + 8U + 4U + 4U + 4U;
constexpr std::size_t checkpoint_fixed_bytes =
    8U + 4U + 2U + 2U + 4U + 2U + 4U + route_critical_hash_size
    + 8U + 8U + 4U + 4U + 4U;

using support::to_byte;
using support::to_u8;

[[nodiscard]] std::byte as_byte(const std::uint8_t value) noexcept {
    return to_byte(value);
}

[[nodiscard]] std::uint8_t as_u8(const std::byte value) noexcept {
    return to_u8(value);
}

void append_u8(ByteBuffer& output, const std::uint8_t value) {
    output.push_back(to_byte(value));
}

void append_u16(ByteBuffer& output, const std::uint16_t value) {
    std::array<std::byte, 2U> buf{};
    support::put_be16(buf.data(), value);
    output.insert(output.end(), buf.begin(), buf.end());
}

void append_u32(ByteBuffer& output, const std::uint32_t value) {
    std::array<std::byte, 4U> buf{};
    support::put_be32(buf.data(), value);
    output.insert(output.end(), buf.begin(), buf.end());
}

void append_u64(ByteBuffer& output, const std::uint64_t value) {
    std::array<std::byte, 8U> buf{};
    support::put_be64(buf.data(), value);
    output.insert(output.end(), buf.begin(), buf.end());
}

void append_raw(ByteBuffer& output, const std::span<const std::byte> bytes) {
    output.insert(output.end(), bytes.begin(), bytes.end());
}

void append_text(ByteBuffer& output, const std::string_view text) {
    output.reserve(output.size() + text.size());
    for (const unsigned char value : text) {
        output.push_back(as_byte(value));
    }
}

void append_magic(ByteBuffer& output, const std::string_view magic) {
    if (magic.size() != 8U) {
        throw EncodingError("persistence magic must contain exactly eight bytes");
    }
    append_text(output, magic);
}

[[nodiscard]] std::uint32_t checked_u32(
    const std::size_t value,
    const std::string_view field) {
    if (value > std::numeric_limits<std::uint32_t>::max()) {
        throw EncodingError(std::string(field) + " exceeds uint32");
    }
    return static_cast<std::uint32_t>(value);
}

[[nodiscard]] std::size_t checked_add(
    const std::size_t left,
    const std::size_t right,
    const std::string_view field) {
    if (left > std::numeric_limits<std::size_t>::max() - right) {
        throw EncodingError(std::string(field) + " size overflows");
    }
    return left + right;
}

class Cursor {
public:
    explicit Cursor(const std::span<const std::byte> bytes) noexcept : bytes_(bytes) {}

    [[nodiscard]] std::span<const std::byte> read_raw(const std::size_t size) {
        if (size > remaining()) {
            throw JournalCorruption("canonical field extends past its frame");
        }
        const auto result = bytes_.subspan(offset_, size);
        offset_ += size;
        return result;
    }

    [[nodiscard]] std::uint8_t read_u8() {
        return as_u8(read_raw(1U).front());
    }

    [[nodiscard]] std::uint16_t read_u16() {
        return support::get_be16(read_raw(2U).data());
    }

    [[nodiscard]] std::uint32_t read_u32() {
        return support::get_be32(read_raw(4U).data());
    }

    [[nodiscard]] std::uint64_t read_u64() {
        return support::get_be64(read_raw(8U).data());
    }

    [[nodiscard]] std::size_t remaining() const noexcept {
        return bytes_.size() - offset_;
    }

    [[nodiscard]] std::size_t offset() const noexcept {
        return offset_;
    }

    void require_end(const std::string_view frame) const {
        if (remaining() != 0U) {
            throw JournalCorruption(std::string(frame) + " has trailing bytes");
        }
    }

private:
    std::span<const std::byte> bytes_;
    std::size_t offset_{0U};
};

[[nodiscard]] bool matches_magic(
    const std::span<const std::byte> bytes,
    const std::string_view magic) noexcept {
    if (bytes.size() < magic.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < magic.size(); ++index) {
        if (as_u8(bytes[index]) != static_cast<unsigned char>(magic[index])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool matches_magic_prefix(
    const std::span<const std::byte> bytes,
    const std::string_view magic) noexcept {
    if (bytes.size() > magic.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < bytes.size(); ++index) {
        if (as_u8(bytes[index]) != static_cast<unsigned char>(magic[index])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::size_t find_magic(
    const std::span<const std::byte> bytes,
    const std::size_t start,
    const std::string_view magic) noexcept {
    if (start >= bytes.size() || magic.size() > bytes.size() - start) {
        return std::string_view::npos;
    }
    for (std::size_t offset = start; offset + magic.size() <= bytes.size(); ++offset) {
        if (matches_magic(bytes.subspan(offset), magic)) {
            return offset;
        }
    }
    return std::string_view::npos;
}

[[nodiscard]] std::string path_string(const std::filesystem::path& path) {
    return path.string();
}

[[noreturn]] void throw_errno_error(
    const std::string_view operation,
    const std::filesystem::path& path,
    const int error_number = errno) {
    throw JournalIoError(
        std::string(operation) + " " + path_string(path) + ": "
        + std::system_category().message(error_number));
}

#ifdef _WIN32
[[noreturn]] void throw_windows_error(
    const std::string_view operation,
    const std::filesystem::path& path,
    const unsigned long error_number = GetLastError()) {
    throw JournalIoError(
        std::string(operation) + " " + path_string(path) + ": "
        + std::system_category().message(static_cast<int>(error_number)));
}
#endif

[[nodiscard]] std::FILE* open_file(
    const std::filesystem::path& path,
    const char* mode
#ifdef _WIN32
    , const wchar_t* wide_mode
#endif
) {
    std::FILE* file = nullptr;
#ifdef _WIN32
    (void)mode;
    file = _wfsopen(path.c_str(), wide_mode, _SH_DENYNO);
    if (file == nullptr) {
        throw_errno_error("cannot open", path);
    }
#else
    file = std::fopen(path.c_str(), mode);
    if (file == nullptr) {
        throw_errno_error("cannot open", path);
    }
#endif
    return file;
}

void write_all(
    std::FILE* const file,
    const std::span<const std::byte> bytes,
    const std::filesystem::path& path) {
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto written = std::fwrite(
            bytes.data() + offset,
            1U,
            bytes.size() - offset,
            file);
        if (written == 0U) {
            throw_errno_error("cannot write", path);
        }
        offset += written;
    }
}

void flush_durable(std::FILE* const file, const std::filesystem::path& path) {
    if (std::fflush(file) != 0) {
        throw_errno_error("cannot flush stdio buffer for", path);
    }
#ifdef _WIN32
    const int descriptor = _fileno(file);
    if (descriptor < 0 || _commit(descriptor) != 0) {
        throw_errno_error("cannot durably flush", path);
    }
#else
    const int descriptor = fileno(file);
    if (descriptor < 0 || fsync(descriptor) != 0) {
        throw_errno_error("cannot durably flush", path);
    }
#endif
}

void close_checked(std::FILE*& file, const std::filesystem::path& path) {
    std::FILE* const closing = file;
    file = nullptr;
    if (std::fclose(closing) != 0) {
        throw_errno_error("cannot close", path);
    }
}

void validate_parent_directory(const std::filesystem::path& path) {
    auto parent = path.parent_path();
    if (parent.empty()) {
        parent = std::filesystem::current_path();
    }
    std::error_code error;
    const bool is_directory = std::filesystem::is_directory(parent, error);
    if (error || !is_directory) {
        throw JournalIoError(
            "persistence parent directory does not exist: " + path_string(parent));
    }
}

void write_new_durable(
    const std::filesystem::path& path,
    const std::span<const std::byte> bytes) {
    std::FILE* file = open_file(
        path,
        "wb"
#ifdef _WIN32
        , L"wb"
#endif
    );
    try {
        write_all(file, bytes, path);
        flush_durable(file, path);
        close_checked(file, path);
    } catch (...) {
        (void)std::fclose(file);
        throw;
    }
}

[[nodiscard]] ByteBuffer read_all(const std::filesystem::path& path) {
    std::error_code error;
    const auto file_size = std::filesystem::file_size(path, error);
    if (error) {
        throw JournalIoError(
            "cannot determine persistence file size for " + path_string(path)
            + ": " + error.message());
    }
    if (file_size > std::numeric_limits<std::size_t>::max()) {
        throw JournalIoError("persistence file is too large to address");
    }
    const auto size = static_cast<std::size_t>(file_size);
    ByteBuffer bytes(size);
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw JournalIoError("cannot read " + path_string(path));
    }
    std::size_t offset = 0U;
    constexpr auto maximum_chunk = static_cast<std::size_t>(1024U * 1024U);
    while (offset < size) {
        const auto chunk = std::min(maximum_chunk, size - offset);
        input.read(
            reinterpret_cast<char*>(bytes.data() + offset),
            static_cast<std::streamsize>(chunk));
        if (input.gcount() != static_cast<std::streamsize>(chunk)) {
            throw JournalIoError("short read from " + path_string(path));
        }
        offset += chunk;
    }
    return bytes;
}

void truncate_durable(
    const std::filesystem::path& path,
    const std::uintmax_t valid_size) {
    if (valid_size > std::numeric_limits<std::uint64_t>::max()) {
        throw JournalIoError("journal truncation offset exceeds uint64");
    }
    std::FILE* file = open_file(
        path,
        "rb+"
#ifdef _WIN32
        , L"rb+"
#endif
    );
    try {
        const int descriptor =
#ifdef _WIN32
            _fileno(file);
        if (descriptor < 0
            || _chsize_s(descriptor, static_cast<std::uint64_t>(valid_size)) != 0) {
            throw_errno_error("cannot truncate", path);
        }
#else
            fileno(file);
        if (descriptor < 0
            || ftruncate(descriptor, static_cast<off_t>(valid_size)) != 0) {
            throw_errno_error("cannot truncate", path);
        }
#endif
        flush_durable(file, path);
        close_checked(file, path);
    } catch (...) {
        (void)std::fclose(file);
        throw;
    }
}

[[nodiscard]] std::filesystem::path lock_path_for(
    const std::filesystem::path& journal_path) {
    auto result = journal_path;
    result += ".lock";
    return result;
}

void validate_header_value(const JournalHeader& header) {
    if (header.schema_version == 0U) {
        throw EncodingError("journal schema version must be positive");
    }
    if (header.account_context.empty()) {
        throw EncodingError("journal account context must not be empty");
    }
    if (header.account_context.size() > maximum_account_context_bytes) {
        throw EncodingError("journal account context is too large");
    }
}

[[nodiscard]] ByteBuffer encode_journal_header(const JournalHeader& header) {
    validate_header_value(header);
    const auto total_size = checked_add(
        journal_header_fixed_bytes,
        header.account_context.size(),
        "journal header");

    ByteBuffer output;
    output.reserve(total_size);
    append_magic(output, journal_magic);
    append_u32(output, checked_u32(total_size, "journal header"));
    append_u16(output, current_journal_format_version);
    append_u16(output, 0U);
    append_u32(output, header.schema_version);
    append_u16(output, static_cast<std::uint16_t>(route_critical_hash_size));
    append_u32(output, checked_u32(header.account_context.size(), "account context"));
    append_raw(output, header.route_critical_hash);
    append_text(output, header.account_context);
    append_u32(output, crc32c(output));
    return output;
}

struct DecodedHeader {
    JournalHeader value;
    std::size_t encoded_size{};
};

[[nodiscard]] DecodedHeader decode_journal_header(
    const std::span<const std::byte> file) {
    if (file.size() < journal_header_fixed_bytes) {
        throw JournalCorruption("journal header is truncated");
    }
    if (!matches_magic(file, journal_magic)) {
        throw JournalCorruption("journal magic is invalid");
    }

    Cursor prefix(file);
    (void)prefix.read_raw(8U);
    const auto total_size = static_cast<std::size_t>(prefix.read_u32());
    if (total_size < journal_header_fixed_bytes || total_size > file.size()) {
        throw JournalCorruption("journal header size is invalid or truncated");
    }
    const auto frame = file.first(total_size);
    Cursor cursor(frame);
    (void)cursor.read_raw(8U);
    (void)cursor.read_u32();
    const auto format_version = cursor.read_u16();
    if (format_version != current_journal_format_version) {
        throw IncompatibleJournal("journal file format version is incompatible");
    }
    if (cursor.read_u16() != 0U) {
        throw JournalCorruption("journal header reserved field is nonzero");
    }

    JournalHeader header;
    header.schema_version = cursor.read_u32();
    const auto hash_size = cursor.read_u16();
    if (hash_size != route_critical_hash_size) {
        throw IncompatibleJournal("journal route-critical hash width is incompatible");
    }
    const auto account_size = static_cast<std::size_t>(cursor.read_u32());
    if (account_size == 0U || account_size > maximum_account_context_bytes) {
        throw JournalCorruption("journal account context length is invalid");
    }
    const auto expected_size = checked_add(
        journal_header_fixed_bytes,
        account_size,
        "journal header");
    if (expected_size != total_size) {
        throw JournalCorruption("journal header fields disagree with its size");
    }
    const auto hash = cursor.read_raw(route_critical_hash_size);
    std::copy(hash.begin(), hash.end(), header.route_critical_hash.begin());
    const auto account = cursor.read_raw(account_size);
    header.account_context.reserve(account_size);
    for (const auto byte : account) {
        header.account_context.push_back(static_cast<char>(as_u8(byte)));
    }
    const auto stored_crc = cursor.read_u32();
    cursor.require_end("journal header");
    if (stored_crc != crc32c(frame.first(frame.size() - 4U))) {
        throw JournalCorruption("journal header CRC32C mismatch");
    }
    if (header.schema_version == 0U) {
        throw JournalCorruption("journal schema version is zero");
    }
    return DecodedHeader{std::move(header), total_size};
}

void require_compatible(
    const JournalHeader& actual,
    const JournalHeader& expected,
    const std::string_view artifact) {
    validate_header_value(expected);
    if (actual.schema_version != expected.schema_version) {
        throw IncompatibleJournal(std::string(artifact) + " schema version differs");
    }
    if (actual.route_critical_hash != expected.route_critical_hash) {
        throw IncompatibleJournal(
            std::string(artifact) + " route-critical hash differs");
    }
    if (actual.account_context != expected.account_context) {
        throw IncompatibleJournal(std::string(artifact) + " account context differs");
    }
}

// Validate the whole batch before the append stream is touched. IDs are
// checked by append_batch under the journal lock.
template<class Record>
[[nodiscard]] std::uint32_t validated_record_bytes(
    const std::span<const Record> inputs) {
    if (inputs.empty()) {
        throw EncodingError("journal batch must contain at least one record");
    }
    if (inputs.size() > maximum_records_per_batch) {
        throw EncodingError("journal batch contains too many records");
    }
    constexpr auto capacity = maximum_batch_bytes - batch_prefix_bytes - batch_commit_bytes;
    std::size_t record_bytes = 0;
    for (const auto& input : inputs) {
        if (input.type == 0U) {
            throw EncodingError("journal record type must be positive");
        }
        if (input.version == 0U) {
            throw EncodingError("journal record version must be positive");
        }
        if (input.payload.size() > maximum_record_payload_bytes) {
            throw EncodingError("journal record payload is too large");
        }
        const auto frame_size = record_fixed_bytes + input.payload.size();
        if (frame_size > capacity - record_bytes) {
            throw EncodingError("journal batch is too large");
        }
        record_bytes += frame_size;
    }
    static_assert(maximum_batch_bytes <= std::numeric_limits<std::uint32_t>::max());
    return static_cast<std::uint32_t>(record_bytes);
}

template<class Record>
void write_batch(
    std::FILE* file, const std::filesystem::path& path,
    const std::span<const Record> records, const std::uint32_t record_bytes,
    const std::uint64_t batch_id, std::uint64_t record_id) {
    const auto count = static_cast<std::uint32_t>(records.size());
    const auto total = static_cast<std::uint32_t>(batch_prefix_bytes + record_bytes + batch_commit_bytes);
    std::array<std::byte, batch_prefix_bytes> prefix{};
    std::memcpy(prefix.data(), batch_magic.data(), batch_magic.size());
    support::put_be32(prefix.data() + 8, total);
    support::put_be16(prefix.data() + 12, current_journal_format_version);
    // Bytes 14–15 are reserved and zero in v1.
    support::put_be64(prefix.data() + 16, batch_id);
    support::put_be32(prefix.data() + 24, count);
    support::put_be32(prefix.data() + 28, record_bytes);

    support::Crc32c batch_crc;
    const auto write_checked = [&](std::span<const std::byte> bytes) {
        batch_crc.update(bytes);
        write_all(file, bytes, path);
    };
    write_checked(prefix);
    for (const auto& record : records) {
        const auto payload_size = static_cast<std::uint32_t>(record.payload.size());
        std::array<std::byte, record_fixed_bytes> header{};
        support::put_be32(header.data(), static_cast<std::uint32_t>(record_fixed_bytes) + payload_size);
        support::put_be16(header.data() + 4, record.type);
        support::put_be16(header.data() + 6, record.version);
        support::put_be64(header.data() + 8, record_id++);
        support::put_be64(header.data() + 16, batch_id);
        support::put_be64(header.data() + 24, record.core_ingress_sequence);
        support::put_be32(header.data() + 32, payload_size);
        support::put_be32(header.data() + 36, crc32c(record.payload));
        write_checked(header);
        write_checked(record.payload);
    }

    std::array<std::byte, batch_commit_bytes> footer{};
    std::memcpy(footer.data(), commit_magic.data(), commit_magic.size());
    support::put_be64(footer.data() + 8, batch_id);
    support::put_be32(footer.data() + 16, count);
    support::put_be32(footer.data() + 20, record_bytes);
    support::put_be32(footer.data() + 24, batch_crc.finish());
    write_all(file, footer, path);
}

[[nodiscard]] ReplayResult parse_journal(
    const std::span<const std::byte> file,
    const JournalHeader& expected_header) {
    const auto decoded_header = decode_journal_header(file);
    require_compatible(decoded_header.value, expected_header, "journal");

    ReplayResult result;
    result.header = decoded_header.value;
    std::size_t offset = decoded_header.encoded_size;
    std::uint64_t expected_record_id = 1U;
    std::uint64_t expected_batch_id = 1U;

    while (offset < file.size()) {
        const auto remaining = file.size() - offset;
        const auto tail = file.subspan(offset);
        if (remaining < batch_prefix_bytes) {
            const bool valid_partial_magic = remaining <= batch_magic.size()
                ? matches_magic_prefix(tail, batch_magic)
                : matches_magic(tail, batch_magic);
            if (!valid_partial_magic) {
                throw JournalCorruption(
                    "bytes after the last committed batch are not a torn batch prefix");
            }
            result.ignored_trailing_bytes = remaining;
            break;
        }
        if (!matches_magic(tail, batch_magic)) {
            throw JournalCorruption("journal batch magic is invalid");
        }

        Cursor prefix(tail.first(batch_prefix_bytes));
        (void)prefix.read_raw(8U);
        const auto total_size = static_cast<std::size_t>(prefix.read_u32());
        const auto format_version = prefix.read_u16();
        if (format_version != current_journal_format_version) {
            throw IncompatibleJournal("journal batch format version is incompatible");
        }
        if (prefix.read_u16() != 0U) {
            throw JournalCorruption("journal batch reserved field is nonzero");
        }
        const auto batch_id = prefix.read_u64();
        const auto record_count = prefix.read_u32();
        const auto record_bytes_size = static_cast<std::size_t>(prefix.read_u32());
        prefix.require_end("journal batch prefix");

        if (record_count == 0U || record_count > maximum_records_per_batch) {
            throw JournalCorruption("journal batch record count is invalid");
        }
        const auto computed_total = checked_add(
            checked_add(batch_prefix_bytes, record_bytes_size, "journal batch"),
            batch_commit_bytes,
            "journal batch");
        if (computed_total != total_size || total_size > maximum_batch_bytes) {
            throw JournalCorruption("journal batch size fields disagree");
        }
        if (total_size > remaining) {
            if (find_magic(file, offset + 1U, batch_magic) != std::string_view::npos) {
                throw JournalCorruption(
                    "an incomplete batch is followed by another batch");
            }
            result.ignored_trailing_bytes = remaining;
            break;
        }
        if (batch_id != expected_batch_id) {
            throw JournalCorruption("journal batch IDs are not contiguous and monotonic");
        }

        const auto frame = file.subspan(offset, total_size);
        const auto records_frame = frame.subspan(batch_prefix_bytes, record_bytes_size);
        const auto commit_frame = frame.last(batch_commit_bytes);
        Cursor commit(commit_frame);
        const auto commit_tag = commit.read_raw(8U);
        if (!matches_magic(commit_tag, commit_magic)) {
            throw JournalCorruption("journal batch commit marker is invalid");
        }
        if (commit.read_u64() != batch_id
            || commit.read_u32() != record_count
            || commit.read_u32() != record_bytes_size) {
            throw JournalCorruption("journal batch commit metadata disagrees");
        }
        const auto stored_batch_crc = commit.read_u32();
        commit.require_end("journal batch commit");
        const auto checked_bytes = frame.first(batch_prefix_bytes + record_bytes_size);
        if (stored_batch_crc != crc32c(checked_bytes)) {
            throw JournalCorruption("journal batch CRC32C mismatch");
        }

        Cursor records(records_frame);
        for (std::uint32_t index = 0U; index < record_count; ++index) {
            if (records.remaining() < record_fixed_bytes) {
                throw JournalCorruption("journal record header is truncated");
            }
            const auto frame_size = static_cast<std::size_t>(records.read_u32());
            if (frame_size < record_fixed_bytes
                || frame_size - 4U > records.remaining()) {
                throw JournalCorruption("journal record frame size is invalid");
            }
            const auto record_start = records.offset();
            JournalRecord record;
            record.type = records.read_u16();
            record.version = records.read_u16();
            record.record_id = records.read_u64();
            record.batch_id = records.read_u64();
            record.core_ingress_sequence = records.read_u64();
            const auto payload_size = static_cast<std::size_t>(records.read_u32());
            const auto payload_crc = records.read_u32();
            if (record.type == 0U || record.version == 0U) {
                throw JournalCorruption("journal record type or version is zero");
            }
            if (record.record_id != expected_record_id) {
                throw JournalCorruption(
                    "journal record IDs are not contiguous and monotonic");
            }
            if (record.batch_id != batch_id) {
                throw JournalCorruption("journal record batch ID disagrees");
            }
            if (payload_size > maximum_record_payload_bytes
                || frame_size != record_fixed_bytes + payload_size) {
                throw JournalCorruption("journal record payload size is invalid");
            }
            const auto payload = records.read_raw(payload_size);
            if (records.offset() - record_start != frame_size - 4U) {
                throw JournalCorruption("journal record frame was not consumed exactly");
            }
            if (payload_crc != crc32c(payload)) {
                throw JournalCorruption("journal record payload CRC32C mismatch");
            }
            record.payload.assign(payload.begin(), payload.end());
            result.records.push_back(std::move(record));
            ++expected_record_id;
        }
        records.require_end("journal records");

        result.last_record_id = expected_record_id - 1U;
        result.last_batch_id = batch_id;
        ++expected_batch_id;
        offset += total_size;
    }

    result.valid_file_bytes = offset;
    result.next_record_id =
        result.last_record_id == std::numeric_limits<std::uint64_t>::max()
        ? 0U
        : result.last_record_id + 1U;
    result.next_batch_id =
        result.last_batch_id == std::numeric_limits<std::uint64_t>::max()
        ? 0U
        : result.last_batch_id + 1U;
    return result;
}

[[nodiscard]] ByteBuffer checkpoint_prefix(const JournalHeader& header) {
    validate_header_value(header);
    ByteBuffer output;
    output.reserve(checkpoint_fixed_bytes + header.account_context.size());
    append_magic(output, checkpoint_magic);
    append_u32(output, 0U);
    append_u16(output, current_journal_format_version);
    append_u16(output, 0U);
    append_u32(output, header.schema_version);
    append_u16(output, static_cast<std::uint16_t>(route_critical_hash_size));
    append_u32(output, checked_u32(header.account_context.size(), "account context"));
    append_raw(output, header.route_critical_hash);
    append_text(output, header.account_context);
    return output;
}

[[nodiscard]] Checkpoint decode_checkpoint(
    const std::span<const std::byte> bytes,
    const JournalHeader& expected_header) {
    if (bytes.size() < checkpoint_fixed_bytes) {
        throw JournalCorruption("checkpoint is truncated");
    }
    if (!matches_magic(bytes, checkpoint_magic)) {
        throw JournalCorruption("checkpoint magic is invalid");
    }
    Cursor cursor(bytes);
    (void)cursor.read_raw(8U);
    const auto total_size = static_cast<std::size_t>(cursor.read_u32());
    if (total_size != bytes.size()) {
        throw JournalCorruption("checkpoint size is invalid");
    }
    if (cursor.read_u16() != current_journal_format_version) {
        throw IncompatibleJournal("checkpoint file format version is incompatible");
    }
    if (cursor.read_u16() != 0U) {
        throw JournalCorruption("checkpoint reserved field is nonzero");
    }

    JournalHeader actual_header;
    actual_header.schema_version = cursor.read_u32();
    if (cursor.read_u16() != route_critical_hash_size) {
        throw IncompatibleJournal("checkpoint route-critical hash width is incompatible");
    }
    const auto account_size = static_cast<std::size_t>(cursor.read_u32());
    if (account_size == 0U || account_size > maximum_account_context_bytes) {
        throw JournalCorruption("checkpoint account context length is invalid");
    }
    const auto hash = cursor.read_raw(route_critical_hash_size);
    std::copy(hash.begin(), hash.end(), actual_header.route_critical_hash.begin());
    const auto account = cursor.read_raw(account_size);
    actual_header.account_context.reserve(account_size);
    for (const auto byte : account) {
        actual_header.account_context.push_back(static_cast<char>(as_u8(byte)));
    }
    require_compatible(actual_header, expected_header, "checkpoint");

    Checkpoint checkpoint;
    checkpoint.last_record_id = cursor.read_u64();
    checkpoint.last_batch_id = cursor.read_u64();
    if ((checkpoint.last_record_id == 0U) != (checkpoint.last_batch_id == 0U)) {
        throw JournalCorruption("checkpoint positions are inconsistent");
    }
    const auto payload_size = static_cast<std::size_t>(cursor.read_u32());
    const auto payload_crc = cursor.read_u32();
    if (payload_size > maximum_checkpoint_payload_bytes
        || cursor.remaining() < 4U
        || payload_size > cursor.remaining() - 4U) {
        throw JournalCorruption("checkpoint payload size is invalid");
    }
    const auto payload = cursor.read_raw(payload_size);
    const auto stored_checkpoint_crc = cursor.read_u32();
    cursor.require_end("checkpoint");
    if (payload_crc != crc32c(payload)) {
        throw JournalCorruption("checkpoint payload CRC32C mismatch");
    }
    if (stored_checkpoint_crc != crc32c(bytes.first(bytes.size() - 4U))) {
        throw JournalCorruption("checkpoint CRC32C mismatch");
    }
    checkpoint.payload.assign(payload.begin(), payload.end());
    return checkpoint;
}

void replace_atomically(
    const std::filesystem::path& temporary,
    const std::filesystem::path& destination,
    [[maybe_unused]] const std::filesystem::path& parent) {
#ifdef _WIN32
    if (MoveFileExW(
            temporary.c_str(),
            destination.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
        == 0) {
        throw_windows_error("cannot atomically replace", destination);
    }
#else
    if (rename(temporary.c_str(), destination.c_str()) != 0) {
        throw_errno_error("cannot atomically replace", destination);
    }
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    const int directory = open(parent.c_str(), flags);
    if (directory < 0) {
        throw_errno_error("cannot open checkpoint directory", parent);
    }
    if (fsync(directory) != 0) {
        const int error = errno;
        close(directory);
        throw_errno_error("cannot durably flush checkpoint directory", parent, error);
    }
    if (close(directory) != 0) {
        throw_errno_error("cannot close checkpoint directory", parent);
    }
#endif
}

}  // namespace

void CanonicalWriter::write_u8(const std::uint8_t value) {
    append_u8(bytes_, value);
}

void CanonicalWriter::write_u16(const std::uint16_t value) {
    append_u16(bytes_, value);
}

void CanonicalWriter::write_u32(const std::uint32_t value) {
    append_u32(bytes_, value);
}

void CanonicalWriter::write_u64(const std::uint64_t value) {
    append_u64(bytes_, value);
}

void CanonicalWriter::write_bool(const bool value) {
    append_u8(bytes_, value ? 1U : 0U);
}

void CanonicalWriter::write_bytes(const std::span<const std::byte> value) {
    append_u32(bytes_, checked_u32(value.size(), "canonical byte field"));
    append_raw(bytes_, value);
}

void CanonicalWriter::write_string(const std::string_view value) {
    append_u32(bytes_, checked_u32(value.size(), "canonical string field"));
    append_text(bytes_, value);
}

const ByteBuffer& CanonicalWriter::bytes() const noexcept {
    return bytes_;
}

ByteBuffer CanonicalWriter::take() && noexcept {
    return std::move(bytes_);
}

CanonicalReader::CanonicalReader(const std::span<const std::byte> bytes) noexcept
    : bytes_(bytes) {}

std::span<const std::byte> CanonicalReader::read_raw(const std::size_t size) {
    if (size > remaining()) {
        throw EncodingError("canonical payload is truncated");
    }
    const auto result = bytes_.subspan(offset_, size);
    offset_ += size;
    return result;
}

std::uint8_t CanonicalReader::read_u8() {
    return as_u8(read_raw(1U).front());
}

std::uint16_t CanonicalReader::read_u16() {
    return support::get_be16(read_raw(2U).data());
}

std::uint32_t CanonicalReader::read_u32() {
    return support::get_be32(read_raw(4U).data());
}

std::uint64_t CanonicalReader::read_u64() {
    return support::get_be64(read_raw(8U).data());
}

bool CanonicalReader::read_bool() {
    const auto value = read_u8();
    if (value > 1U) {
        throw EncodingError("canonical Boolean must be zero or one");
    }
    return value == 1U;
}

ByteBuffer CanonicalReader::read_bytes() {
    const auto size = static_cast<std::size_t>(read_u32());
    const auto value = read_raw(size);
    return ByteBuffer(value.begin(), value.end());
}

std::string CanonicalReader::read_string() {
    const auto size = static_cast<std::size_t>(read_u32());
    const auto value = read_raw(size);
    std::string result;
    result.reserve(size);
    for (const auto byte : value) {
        result.push_back(static_cast<char>(as_u8(byte)));
    }
    return result;
}

std::size_t CanonicalReader::remaining() const noexcept {
    return bytes_.size() - offset_;
}

void CanonicalReader::require_end() const {
    if (remaining() != 0U) {
        throw EncodingError("canonical payload has trailing bytes");
    }
}

std::uint32_t crc32c(const std::span<const std::byte> bytes) noexcept {
    return support::crc32c(bytes);
}

struct ExclusiveFileLock::Impl {
    explicit Impl(const std::filesystem::path& lock_path) : path(lock_path) {
#ifdef _WIN32
        handle = CreateFileW(
            path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            throw JournalLockError(
                "cannot open journal lock " + path_string(path) + ": "
                + std::system_category().message(static_cast<int>(GetLastError())));
        }
        if (LockFileEx(
                handle,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                0U,
                1U,
                0U,
                &overlapped)
            == 0) {
            const auto error = GetLastError();
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
            throw JournalLockError(
                "journal is already locked: " + path_string(path) + ": "
                + std::system_category().message(static_cast<int>(error)));
        }
#else
        descriptor = open(path.c_str(), O_RDWR | O_CREAT, S_IRUSR | S_IWUSR);
        if (descriptor < 0) {
            throw JournalLockError(
                "cannot open journal lock " + path_string(path) + ": "
                + std::system_category().message(errno));
        }
        if (flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
            const int error = errno;
            close(descriptor);
            descriptor = -1;
            throw JournalLockError(
                "journal is already locked: " + path_string(path) + ": "
                + std::system_category().message(error));
        }
#endif
    }

    ~Impl() {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) {
            (void)UnlockFileEx(handle, 0U, 1U, 0U, &overlapped);
            (void)CloseHandle(handle);
        }
#else
        if (descriptor >= 0) {
            (void)flock(descriptor, LOCK_UN);
            (void)close(descriptor);
        }
#endif
    }

    std::filesystem::path path;
#ifdef _WIN32
    HANDLE handle{INVALID_HANDLE_VALUE};
    OVERLAPPED overlapped{};
#else
    int descriptor{-1};
#endif
};

ExclusiveFileLock::ExclusiveFileLock(const std::filesystem::path& path)
    : impl_(std::make_unique<Impl>(path)) {}

ExclusiveFileLock::~ExclusiveFileLock() = default;
ExclusiveFileLock::ExclusiveFileLock(ExclusiveFileLock&&) noexcept = default;
ExclusiveFileLock& ExclusiveFileLock::operator=(ExclusiveFileLock&&) noexcept = default;

const std::filesystem::path& ExclusiveFileLock::path() const noexcept {
    static const std::filesystem::path empty;
    return impl_ ? impl_->path : empty;
}

struct Journal::Impl {
    template<class Record> BatchCommit append(std::span<const Record> records);
    Impl(std::filesystem::path journal_path, JournalHeader expected)
        : path(std::move(journal_path)),
          expected_header(std::move(expected)),
          lock(lock_path_for(path)) {
        validate_parent_directory(path);
        validate_header_value(expected_header);

        std::error_code error;
        const bool exists = std::filesystem::exists(path, error);
        if (error) {
            throw JournalIoError(
                "cannot inspect journal " + path_string(path) + ": " + error.message());
        }
        if (!exists || std::filesystem::file_size(path, error) == 0U) {
            if (error) {
                throw JournalIoError(
                    "cannot inspect journal " + path_string(path) + ": "
                    + error.message());
            }
            const auto header_bytes = encode_journal_header(expected_header);
            write_new_durable(path, header_bytes);
        }

        auto replayed = parse_journal(read_all(path), expected_header);
        recovered_trailing = replayed.ignored_trailing_bytes;
        if (recovered_trailing != 0U) {
            truncate_durable(path, replayed.valid_file_bytes);
        }
        next_record = replayed.next_record_id;
        next_batch = replayed.next_batch_id;
        file = open_file(
            path,
            "ab"
#ifdef _WIN32
            , L"ab"
#endif
        );
        if (std::setvbuf(file, write_buffer.data(), _IOFBF, write_buffer.size()) != 0) {
            (void)std::fclose(file);
            throw JournalIoError("cannot configure append buffer for " + path_string(path));
        }
    }

    ~Impl() {
        if (file != nullptr) {
            (void)std::fclose(file);
        }
    }

    std::filesystem::path path;
    JournalHeader expected_header;
    ExclusiveFileLock lock;
    std::array<char, 4096> write_buffer{};
    std::FILE* file{nullptr};
    mutable std::mutex mutex;
    std::uint64_t next_record{1U};
    std::uint64_t next_batch{1U};
    std::uintmax_t recovered_trailing{};
    bool poisoned{false};
};

Journal::Journal(std::filesystem::path path, JournalHeader expected_header)
    : impl_(std::make_unique<Impl>(std::move(path), std::move(expected_header))) {}

Journal::~Journal() = default;
Journal::Journal(Journal&&) noexcept = default;
Journal& Journal::operator=(Journal&&) noexcept = default;

template<class Record>
BatchCommit Journal::Impl::append(std::span<const Record> records) {
    std::scoped_lock guard(this->mutex);
    if (this->poisoned) {
        throw JournalIoError("journal cannot append after an earlier write failure");
    }
    if (this->next_record == 0U || this->next_batch == 0U) {
        throw PersistenceError("journal monotonic ID space is exhausted");
    }
    if (!records.empty()
        && records.size() - 1U
            > std::numeric_limits<std::uint64_t>::max() - this->next_record) {
        throw PersistenceError("journal monotonic record ID space is exhausted");
    }

    const auto first_record = this->next_record;
    const auto batch_id = this->next_batch;
    const auto record_bytes = validated_record_bytes(records);
    try {
        write_batch(this->file, this->path, records, record_bytes, batch_id, first_record);
        flush_durable(this->file, this->path);
    } catch (...) {
        this->poisoned = true;
        throw;
    }

    const auto count = static_cast<std::uint64_t>(records.size());
    const auto last_record = first_record + count - 1U;
    this->next_record = last_record == std::numeric_limits<std::uint64_t>::max()
        ? 0U
        : last_record + 1U;
    this->next_batch = batch_id == std::numeric_limits<std::uint64_t>::max()
        ? 0U
        : batch_id + 1U;
    return BatchCommit{
        batch_id,
        first_record,
        last_record,
        static_cast<std::uint32_t>(records.size())};
}

BatchCommit Journal::append_batch(std::span<const RecordInput> records) {
    return impl_->append(records);
}

BatchCommit Journal::append_views(std::span<const RecordView> records) {
    return impl_->append(records);
}

ReplayResult Journal::replay() const {
    std::scoped_lock guard(impl_->mutex);
    return parse_journal(read_all(impl_->path), impl_->expected_header);
}

const std::filesystem::path& Journal::path() const noexcept {
    return impl_->path;
}

const JournalHeader& Journal::header() const noexcept {
    return impl_->expected_header;
}

std::uint64_t Journal::next_record_id() const noexcept {
    return impl_->next_record;
}

std::uint64_t Journal::next_batch_id() const noexcept {
    return impl_->next_batch;
}

std::uintmax_t Journal::recovered_trailing_bytes() const noexcept {
    return impl_->recovered_trailing;
}

CheckpointWriter::CheckpointWriter(std::filesystem::path path, const JournalHeader& header)
    : path_(std::move(path)), temporary_(path_), parent_(path_.parent_path()), prefix_(checkpoint_prefix(header)) {
    temporary_ += ".tmp";
    if (parent_.empty()) parent_ = std::filesystem::current_path();
}

void CheckpointWriter::write(std::uint64_t last_record, std::uint64_t last_batch, std::span<const std::byte> payload) {
    if (payload.size() > maximum_checkpoint_payload_bytes)
        throw EncodingError("checkpoint payload is too large");
    if ((last_record == 0) != (last_batch == 0))
        throw EncodingError("checkpoint record and batch positions must both be zero or positive");

    std::array<std::byte, 24> position{};
    std::array<std::byte, 4> checksum{};
    const auto size = prefix_.size() + position.size() + payload.size() + checksum.size();
    support::put_be32(prefix_.data() + checkpoint_magic.size(), checked_u32(size, "checkpoint"));
    support::put_be64(position.data(), last_record);
    support::put_be64(position.data() + 8, last_batch);
    support::put_be32(position.data() + 16, static_cast<std::uint32_t>(payload.size()));
    support::put_be32(position.data() + 20, crc32c(payload));
    support::Crc32c crc;
    crc.update(prefix_);
    crc.update(position);
    crc.update(payload);
    support::put_be32(checksum.data(), crc.finish());

    std::FILE* file = open_file(temporary_, "wb"
#ifdef _WIN32
                                , L"wb"
#endif
    );
    try {
        write_all(file, prefix_, temporary_);
        write_all(file, position, temporary_);
        write_all(file, payload, temporary_);
        write_all(file, checksum, temporary_);
        flush_durable(file, temporary_);
        close_checked(file, temporary_);
        replace_atomically(temporary_, path_, parent_);
    } catch (...) {
        if (file) std::fclose(file);
        std::error_code ignored;
        (void)std::filesystem::remove(temporary_, ignored);
        throw;
    }
}

void CheckpointStore::write_atomic(const std::filesystem::path& path, const JournalHeader& header,
                                   const Checkpoint& checkpoint) {
    CheckpointWriter(path, header).write(checkpoint.last_record_id, checkpoint.last_batch_id, checkpoint.payload);
}

std::optional<Checkpoint> CheckpointStore::read(
    const std::filesystem::path& path,
    const JournalHeader& expected_header) {
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error) {
        throw JournalIoError(
            "cannot inspect checkpoint " + path_string(path) + ": " + error.message());
    }
    if (!exists) {
        return std::nullopt;
    }
    return decode_checkpoint(read_all(path), expected_header);
}

}  // namespace sorx::persistence



