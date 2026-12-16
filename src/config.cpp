#include "sorx/config.hpp"

#include "sorx/support/endian_io.hpp"
#include "sorx/support/sha256.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace sorx::config {
namespace {

enum class SectionKind : std::uint8_t {
    Sorx,
    Persistence,
    Daemon,
    Instrument,
    Venue,
    Route,
};

struct RawField final {
    std::string value;
    std::size_t line{};
};

struct RawSection final {
    SectionKind kind{SectionKind::Sorx};
    std::size_t line{};
    std::string label;
    std::map<std::string, RawField> fields;
};

struct RawDocument final {
    RawSection sorx{SectionKind::Sorx, 1U, "sorx", {}};
    std::optional<RawSection> persistence;
    std::optional<RawSection> daemon;
    std::vector<RawSection> instruments;
    std::vector<RawSection> venues;
    std::vector<RawSection> routes;
    bool has_instruments_block{};
    bool has_venues_block{};
    bool has_routes_block{};
    std::vector<ConfigurationError> errors;
};

[[nodiscard]] std::string_view trim(const std::string_view value) noexcept {
    std::size_t first = 0;
    while (first < value.size() &&
           std::isspace(static_cast<unsigned char>(value[first])) != 0) {
        ++first;
    }
    std::size_t last = value.size();
    while (last > first &&
           std::isspace(static_cast<unsigned char>(value[last - 1])) != 0) {
        --last;
    }
    return value.substr(first, last - first);
}

void add_error(
    std::vector<ConfigurationError>& errors,
    const ConfigurationErrorCode code,
    const std::size_t line,
    std::string section,
    std::string field,
    std::string message) {
    errors.push_back(ConfigurationError{
        code,
        line,
        std::move(section),
        std::move(field),
        std::move(message),
    });
}

[[nodiscard]] bool valid_key(const std::string_view key) noexcept {
    if (key.empty() || key.front() < 'a' || key.front() > 'z') {
        return false;
    }
    return std::all_of(key.begin(), key.end(), [](const char value) {
        return (value >= 'a' && value <= 'z') ||
               (value >= '0' && value <= '9') || value == '_';
    });
}

// Strips YAML `# ...` comments outside double quotes (requiring `#` to be at
// start of line or preceded by a space) and detects raw tab indentation/tokens.
[[nodiscard]] bool strip_comment_and_check_tabs(
    const std::string_view raw_line,
    std::string_view& without_comment,
    bool& has_unquoted_tab) noexcept {
    bool in_quotes = false;
    bool escaped = false;
    has_unquoted_tab = false;
    for (std::size_t idx = 0; idx < raw_line.size(); ++idx) {
        const char ch = raw_line[idx];
        if (in_quotes) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_quotes = false;
            }
            continue;
        }
        if (ch == '\t') {
            has_unquoted_tab = true;
            return false;
        }
        if (ch == '"') {
            in_quotes = true;
            continue;
        }
        if (ch == '#' && (idx == 0U || raw_line[idx - 1U] == ' ')) {
            without_comment = raw_line.substr(0U, idx);
            return true;
        }
    }
    if (in_quotes) {
        return false;
    }
    without_comment = raw_line;
    return true;
}

[[nodiscard]] std::optional<std::string> parse_yaml_scalar(
    const std::string_view raw_value,
    const std::size_t line,
    const std::string& section,
    const std::string& key,
    std::vector<ConfigurationError>& errors) {
    const std::string_view trimmed = trim(raw_value);
    if (trimmed.empty()) {
        add_error(
            errors,
            ConfigurationErrorCode::Syntax,
            line,
            section,
            key,
            "missing scalar value after ':'");
        return std::nullopt;
    }
    if (trimmed.front() == '"') {
        if (trimmed.size() < 2U || trimmed.back() != '"') {
            add_error(
                errors,
                ConfigurationErrorCode::Syntax,
                line,
                section,
                key,
                "unterminated double-quoted YAML string");
            return std::nullopt;
        }
        std::string out;
        out.reserve(trimmed.size() - 2U);
        for (std::size_t idx = 1U; idx + 1U < trimmed.size(); ++idx) {
            const char ch = trimmed[idx];
            if (ch == '\\') {
                if (idx + 2U >= trimmed.size()) {
                    add_error(
                        errors,
                        ConfigurationErrorCode::Syntax,
                        line,
                        section,
                        key,
                        "dangling escape in quoted YAML string");
                    return std::nullopt;
                }
                const char next = trimmed[++idx];
                switch (next) {
                    case '"':
                    case '\\':
                    case '/':
                        out.push_back(next);
                        break;
                    default:
                        add_error(
                            errors,
                            ConfigurationErrorCode::Syntax,
                            line,
                            section,
                            key,
                            "unsupported escape sequence in quoted YAML string");
                        return std::nullopt;
                }
            } else if (ch == '"') {
                add_error(
                    errors,
                    ConfigurationErrorCode::Syntax,
                    line,
                    section,
                    key,
                    "unescaped quote inside double-quoted YAML string");
                return std::nullopt;
            } else {
                out.push_back(ch);
            }
        }
        return out;
    }
    const char first = trimmed.front();
    if (first == '\'' || first == '[' || first == '{' || first == '|' ||
        first == '>' || first == '&' || first == '*' || first == '!') {
        add_error(
            errors,
            ConfigurationErrorCode::Syntax,
            line,
            section,
            key,
            "flow collections, anchors, tags, and single-quoted scalars are not permitted");
        return std::nullopt;
    }
    return std::string{trimmed};
}

[[nodiscard]] bool split_key_colon_value(
    const std::string_view content,
    std::string_view& out_key,
    std::string_view& out_rest) noexcept {
    const std::size_t colon = content.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    out_key = trim(content.substr(0U, colon));
    const std::string_view after = content.substr(colon + 1U);
    if (!after.empty() && after.front() != ' ') {
        return false;
    }
    out_rest = trim(after);
    return true;
}

void insert_field(
    RawSection& section,
    const std::string_view key,
    std::string value,
    const std::size_t line,
    std::vector<ConfigurationError>& errors) {
    const auto [it, inserted] =
        section.fields.emplace(std::string{key}, RawField{std::move(value), line});
    static_cast<void>(it);
    if (!inserted) {
        add_error(
            errors,
            ConfigurationErrorCode::DuplicateField,
            line,
            section.label,
            std::string{key},
            "duplicate YAML key in mapping");
    }
}

[[nodiscard]] RawDocument parse_raw_yaml_document(const std::string_view text) {
    enum class BlockContext : std::uint8_t {
        Root,
        Mapping,
        Sequence,
        UnknownSkip,
    };

    RawDocument document;
    BlockContext context = BlockContext::Root;
    RawSection* active_mapping = nullptr;
    std::vector<RawSection>* active_sequence = nullptr;
    SectionKind active_seq_kind = SectionKind::Instrument;
    std::string active_seq_name;
    std::optional<std::size_t> mapping_indent;
    std::optional<std::size_t> seq_dash_indent;
    std::optional<std::size_t> seq_item_indent;
    bool seen_content = false;
    bool seen_doc_end = false;

    std::size_t position = 0U;
    std::size_t line_number = 1U;
    bool done = false;
    while (!done) {
        const auto newline = text.find('\n', position);
        const auto end = newline == std::string_view::npos ? text.size() : newline;
        auto raw_line = text.substr(position, end - position);
        done = newline == std::string_view::npos;
        position = done ? text.size() : newline + 1U;

        if (!raw_line.empty() && raw_line.back() == '\r') {
            raw_line.remove_suffix(1U);
        }
        if (line_number == 1U && raw_line.size() >= 3U &&
            static_cast<unsigned char>(raw_line[0]) == 0xefU &&
            static_cast<unsigned char>(raw_line[1]) == 0xbbU &&
            static_cast<unsigned char>(raw_line[2]) == 0xbfU) {
            raw_line.remove_prefix(3U);
        }

        std::string_view clean_line;
        bool has_tab = false;
        if (!strip_comment_and_check_tabs(raw_line, clean_line, has_tab)) {
            add_error(
                document.errors,
                ConfigurationErrorCode::Syntax,
                line_number,
                "document",
                {},
                has_tab ? "tabs are not permitted in YAML configuration"
                        : "unterminated double-quoted YAML string");
            ++line_number;
            continue;
        }

        std::size_t indent = 0U;
        while (indent < clean_line.size() && clean_line[indent] == ' ') {
            ++indent;
        }
        const std::string_view content = trim(clean_line.substr(indent));
        if (content.empty()) {
            ++line_number;
            continue;
        }
        if (seen_doc_end) {
            add_error(
                document.errors,
                ConfigurationErrorCode::Syntax,
                line_number,
                "document",
                {},
                "multiple YAML documents are not supported");
            ++line_number;
            continue;
        }
        if (indent == 0U && content == "---") {
            if (seen_content) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    "document",
                    {},
                    "unexpected secondary YAML document start '---'");
            }
            ++line_number;
            continue;
        }
        if (indent == 0U && content == "...") {
            seen_doc_end = true;
            ++line_number;
            continue;
        }
        seen_content = true;

        // Returning to column 0 closes any active nested block.
        if (indent == 0U &&
            !(context == BlockContext::Sequence && content.starts_with("-"))) {
            context = BlockContext::Root;
            active_mapping = nullptr;
            active_sequence = nullptr;
            mapping_indent.reset();
            seq_dash_indent.reset();
            seq_item_indent.reset();
        }

        if (context == BlockContext::UnknownSkip) {
            ++line_number;
            continue;
        }

        if (context == BlockContext::Root) {
            if (indent != 0U) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    "sorx",
                    {},
                    "unexpected indentation at root level");
                ++line_number;
                continue;
            }
            if (content.front() == '[' || content.front() == ';' ||
                content.starts_with("-")) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    "sorx",
                    {},
                    "invalid root YAML mapping entry");
                ++line_number;
                continue;
            }
            std::string_view key;
            std::string_view rest;
            if (!split_key_colon_value(content, key, rest) || !valid_key(key)) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    "sorx",
                    {},
                    "expected 'key: value' or 'section:' in root YAML mapping");
                ++line_number;
                continue;
            }
            if (rest.empty()) {
                // Block mapping or sequence header.
                if (key == "persistence") {
                    if (document.persistence.has_value()) {
                        add_error(
                            document.errors,
                            ConfigurationErrorCode::DuplicateSection,
                            line_number,
                            "persistence",
                            {},
                            "duplicate 'persistence' block");
                        context = BlockContext::UnknownSkip;
                    } else {
                        document.persistence = RawSection{
                            SectionKind::Persistence, line_number, "persistence", {}};
                        active_mapping = &*document.persistence;
                        mapping_indent.reset();
                        context = BlockContext::Mapping;
                    }
                } else if (key == "daemon") {
                    if (document.daemon.has_value()) {
                        add_error(
                            document.errors,
                            ConfigurationErrorCode::DuplicateSection,
                            line_number,
                            "daemon",
                            {},
                            "duplicate 'daemon' block");
                        context = BlockContext::UnknownSkip;
                    } else {
                        document.daemon = RawSection{
                            SectionKind::Daemon, line_number, "daemon", {}};
                        active_mapping = &*document.daemon;
                        mapping_indent.reset();
                        context = BlockContext::Mapping;
                    }
                } else if (key == "instruments") {
                    if (document.has_instruments_block) {
                        add_error(
                            document.errors,
                            ConfigurationErrorCode::DuplicateSection,
                            line_number,
                            "instruments",
                            {},
                            "duplicate 'instruments' sequence");
                        context = BlockContext::UnknownSkip;
                    } else {
                        document.has_instruments_block = true;
                        active_sequence = &document.instruments;
                        active_seq_kind = SectionKind::Instrument;
                        active_seq_name = "instruments";
                        seq_dash_indent.reset();
                        seq_item_indent.reset();
                        context = BlockContext::Sequence;
                    }
                } else if (key == "venues") {
                    if (document.has_venues_block) {
                        add_error(
                            document.errors,
                            ConfigurationErrorCode::DuplicateSection,
                            line_number,
                            "venues",
                            {},
                            "duplicate 'venues' sequence");
                        context = BlockContext::UnknownSkip;
                    } else {
                        document.has_venues_block = true;
                        active_sequence = &document.venues;
                        active_seq_kind = SectionKind::Venue;
                        active_seq_name = "venues";
                        seq_dash_indent.reset();
                        seq_item_indent.reset();
                        context = BlockContext::Sequence;
                    }
                } else if (key == "routes") {
                    if (document.has_routes_block) {
                        add_error(
                            document.errors,
                            ConfigurationErrorCode::DuplicateSection,
                            line_number,
                            "routes",
                            {},
                            "duplicate 'routes' sequence");
                        context = BlockContext::UnknownSkip;
                    } else {
                        document.has_routes_block = true;
                        active_sequence = &document.routes;
                        active_seq_kind = SectionKind::Route;
                        active_seq_name = "routes";
                        seq_dash_indent.reset();
                        seq_item_indent.reset();
                        context = BlockContext::Sequence;
                    }
                } else {
                    add_error(
                        document.errors,
                        ConfigurationErrorCode::UnknownSection,
                        line_number,
                        std::string{key},
                        {},
                        "unknown top-level YAML block");
                    context = BlockContext::UnknownSkip;
                }
            } else {
                const auto scalar = parse_yaml_scalar(
                    rest, line_number, "sorx", std::string{key}, document.errors);
                if (scalar.has_value()) {
                    insert_field(
                        document.sorx, key, *scalar, line_number, document.errors);
                }
            }
            ++line_number;
            continue;
        }

        if (context == BlockContext::Mapping && active_mapping != nullptr) {
            if (!mapping_indent.has_value()) {
                mapping_indent = indent;
            } else if (indent != *mapping_indent) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    active_mapping->label,
                    {},
                    "inconsistent indentation inside YAML mapping");
                ++line_number;
                continue;
            }
            std::string_view key;
            std::string_view rest;
            if (!split_key_colon_value(content, key, rest) || !valid_key(key) ||
                rest.empty()) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    active_mapping->label,
                    {},
                    "expected 'key: value' inside YAML mapping");
                ++line_number;
                continue;
            }
            const auto scalar = parse_yaml_scalar(
                rest,
                line_number,
                active_mapping->label,
                std::string{key},
                document.errors);
            if (scalar.has_value()) {
                insert_field(
                    *active_mapping, key, *scalar, line_number, document.errors);
            }
            ++line_number;
            continue;
        }

        if (context == BlockContext::Sequence && active_sequence != nullptr) {
            const bool is_dash =
                content == "-" || content.starts_with("- ");
            if (is_dash &&
                (!seq_dash_indent.has_value() || indent == *seq_dash_indent)) {
                if (!seq_dash_indent.has_value()) {
                    seq_dash_indent = indent;
                }
                seq_item_indent.reset();
                const std::string item_label =
                    active_seq_name + "[" +
                    std::to_string(active_sequence->size()) + "]";
                active_sequence->push_back(
                    RawSection{active_seq_kind, line_number, item_label, {}});
                RawSection& current_item = active_sequence->back();
                if (content.size() > 2U) {
                    const std::string_view inline_entry =
                        trim(content.substr(2U));
                    seq_item_indent = indent + 2U;
                    std::string_view key;
                    std::string_view rest;
                    if (!split_key_colon_value(inline_entry, key, rest) ||
                        !valid_key(key) || rest.empty()) {
                        add_error(
                            document.errors,
                            ConfigurationErrorCode::Syntax,
                            line_number,
                            current_item.label,
                            {},
                            "expected '- key: value' in YAML sequence item");
                    } else {
                        const auto scalar = parse_yaml_scalar(
                            rest,
                            line_number,
                            current_item.label,
                            std::string{key},
                            document.errors);
                        if (scalar.has_value()) {
                            insert_field(
                                current_item,
                                key,
                                *scalar,
                                line_number,
                                document.errors);
                        }
                    }
                }
                ++line_number;
                continue;
            }

            if (active_sequence->empty() || !seq_dash_indent.has_value() ||
                indent <= *seq_dash_indent) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    active_seq_name,
                    {},
                    "expected '- ' sequence item or valid item indentation");
                ++line_number;
                continue;
            }
            if (!seq_item_indent.has_value()) {
                seq_item_indent = indent;
            } else if (indent != *seq_item_indent) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    active_sequence->back().label,
                    {},
                    "inconsistent indentation inside YAML sequence item");
                ++line_number;
                continue;
            }
            RawSection& current_item = active_sequence->back();
            std::string_view key;
            std::string_view rest;
            if (!split_key_colon_value(content, key, rest) || !valid_key(key) ||
                rest.empty()) {
                add_error(
                    document.errors,
                    ConfigurationErrorCode::Syntax,
                    line_number,
                    current_item.label,
                    {},
                    "expected 'key: value' inside YAML sequence item");
                ++line_number;
                continue;
            }
            const auto scalar = parse_yaml_scalar(
                rest,
                line_number,
                current_item.label,
                std::string{key},
                document.errors);
            if (scalar.has_value()) {
                insert_field(
                    current_item, key, *scalar, line_number, document.errors);
            }
            ++line_number;
            continue;
        }

        ++line_number;
    }

    return document;
}

struct UnsignedParse final {
    bool ok{};
    bool overflow{};
    std::uint64_t value{};
};

[[nodiscard]] UnsignedParse parse_unsigned_text(
    const std::string_view text) noexcept {
    if (text.empty() ||
        !std::all_of(text.begin(), text.end(), [](const unsigned char value) {
            return std::isdigit(value) != 0;
        })) {
        return {};
    }
    std::uint64_t value = 0;
    const auto result =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec == std::errc::result_out_of_range) {
        return UnsignedParse{false, true, 0};
    }
    return UnsignedParse{
        result.ec == std::errc{} && result.ptr == text.data() + text.size(),
        false,
        value,
    };
}

struct SignedParse final {
    bool ok{};
    bool overflow{};
    std::int64_t value{};
};

[[nodiscard]] SignedParse parse_signed_text(
    const std::string_view text) noexcept {
    if (text.empty()) {
        return {};
    }
    const auto digits = text.front() == '-' ? text.substr(1) : text;
    if (digits.empty() ||
        !std::all_of(digits.begin(), digits.end(), [](const unsigned char value) {
            return std::isdigit(value) != 0;
        })) {
        return {};
    }
    std::int64_t value = 0;
    const auto result =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec == std::errc::result_out_of_range) {
        return SignedParse{false, true, 0};
    }
    return SignedParse{
        result.ec == std::errc{} && result.ptr == text.data() + text.size(),
        false,
        value,
    };
}

void validate_fields(
    const RawSection& section,
    const std::initializer_list<std::string_view> required,
    const std::initializer_list<std::string_view> optional,
    std::vector<ConfigurationError>& errors) {
    const auto allowed = [&](const std::string_view candidate) noexcept {
        return std::find(required.begin(), required.end(), candidate) !=
                   required.end() ||
               std::find(optional.begin(), optional.end(), candidate) !=
                   optional.end();
    };
    for (const auto& [name, field] : section.fields) {
        if (!allowed(name)) {
            add_error(
                errors,
                ConfigurationErrorCode::UnknownField,
                field.line,
                section.label,
                name,
                "unknown YAML key in mapping");
        }
    }
    for (const auto name : required) {
        if (!section.fields.contains(std::string{name})) {
            add_error(
                errors,
                ConfigurationErrorCode::MissingField,
                section.line,
                section.label,
                std::string{name},
                "required field is missing");
        }
    }
}

[[nodiscard]] const RawField* find_field(
    const RawSection& section,
    const std::string_view name) noexcept {
    const auto found = section.fields.find(std::string{name});
    return found == section.fields.end() ? nullptr : &found->second;
}

[[nodiscard]] std::optional<std::string> parse_identity_field(
    const RawSection& section,
    const std::string_view name,
    std::vector<ConfigurationError>& errors) {
    const auto* field = find_field(section, name);
    if (field == nullptr) {
        return std::nullopt;
    }
    const auto& value = field->value;
    const bool has_control = std::any_of(
        value.begin(), value.end(), [](const char character) {
            return static_cast<unsigned char>(character) < 0x20U ||
                   static_cast<unsigned char>(character) == 0x7fU;
        });
    if (value.empty() || value.size() > 255 || has_control) {
        add_error(
            errors,
            ConfigurationErrorCode::InvalidValue,
            field->line,
            section.label,
            std::string{name},
            "value must contain 1 to 255 non-control bytes");
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] std::optional<std::uint64_t> parse_unsigned_field(
    const RawSection& section,
    const std::string_view name,
    const std::uint64_t minimum,
    const std::uint64_t maximum,
    std::vector<ConfigurationError>& errors) {
    const auto* field = find_field(section, name);
    if (field == nullptr) {
        return std::nullopt;
    }
    const auto parsed = parse_unsigned_text(field->value);
    if (!parsed.ok) {
        add_error(
            errors,
            parsed.overflow ? ConfigurationErrorCode::Overflow
                            : ConfigurationErrorCode::InvalidValue,
            field->line,
            section.label,
            std::string{name},
            parsed.overflow ? "unsigned integer is out of range"
                            : "value must be an unsigned decimal integer");
        return std::nullopt;
    }
    if (parsed.value < minimum || parsed.value > maximum) {
        add_error(
            errors,
            parsed.value > maximum ? ConfigurationErrorCode::Overflow
                                   : ConfigurationErrorCode::InvalidValue,
            field->line,
            section.label,
            std::string{name},
            "unsigned integer violates the configured range");
        return std::nullopt;
    }
    return parsed.value;
}

[[nodiscard]] std::optional<std::int64_t> parse_signed_field(
    const RawSection& section,
    const std::string_view name,
    const std::int64_t minimum,
    const std::int64_t maximum,
    std::vector<ConfigurationError>& errors) {
    const auto* field = find_field(section, name);
    if (field == nullptr) {
        return std::nullopt;
    }
    const auto parsed = parse_signed_text(field->value);
    if (!parsed.ok) {
        add_error(
            errors,
            parsed.overflow ? ConfigurationErrorCode::Overflow
                            : ConfigurationErrorCode::InvalidValue,
            field->line,
            section.label,
            std::string{name},
            parsed.overflow ? "signed integer is out of range"
                            : "value must be a signed decimal integer");
        return std::nullopt;
    }
    if (parsed.value < minimum || parsed.value > maximum) {
        add_error(
            errors,
            ConfigurationErrorCode::InvalidValue,
            field->line,
            section.label,
            std::string{name},
            "signed integer violates the configured range");
        return std::nullopt;
    }
    return parsed.value;
}

[[nodiscard]] std::optional<bool> parse_bool_field(
    const RawSection& section,
    const std::string_view name,
    std::vector<ConfigurationError>& errors) {
    const auto* field = find_field(section, name);
    if (field == nullptr) {
        return std::nullopt;
    }
    if (field->value == "true") {
        return true;
    }
    if (field->value == "false") {
        return false;
    }
    add_error(
        errors,
        ConfigurationErrorCode::InvalidValue,
        field->line,
        section.label,
        std::string{name},
        "boolean must be exactly 'true' or 'false'");
    return std::nullopt;
}

[[nodiscard]] std::optional<AdminState> parse_admin_field(
    const RawSection& section,
    std::vector<ConfigurationError>& errors) {
    constexpr std::string_view name{"admin_state"};
    const auto* field = find_field(section, name);
    if (field == nullptr) {
        return std::nullopt;
    }
    if (field->value == "UP") {
        return AdminState::Up;
    }
    if (field->value == "DOWN") {
        return AdminState::Down;
    }
    add_error(
        errors,
        ConfigurationErrorCode::InvalidValue,
        field->line,
        section.label,
        std::string{name},
        "admin_state must be exactly 'UP' or 'DOWN'");
    return std::nullopt;
}

[[nodiscard]] bool is_ipv4_loopback_host(const std::string_view host) noexcept {
    if (host == "localhost") {
        return true;
    }
    std::array<std::uint64_t, 4U> octets{};
    std::size_t start = 0U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        const std::size_t dot =
            index == 3U ? host.size() : host.find('.', start);
        if (dot == std::string_view::npos || dot <= start ||
            (index == 3U && host.find('.', start) != std::string_view::npos)) {
            return false;
        }
        const auto part = host.substr(start, dot - start);
        if (part.size() > 1U && part.front() == '0') {
            return false;
        }
        const auto parsed = parse_unsigned_text(part);
        if (!parsed.ok || parsed.value > 255U) {
            return false;
        }
        octets[index] = parsed.value;
        start = dot + 1U;
    }
    return octets[0] == 127U;
}

[[nodiscard]] bool is_ipv4_address_text(const std::string_view host) noexcept {
    std::size_t start = 0U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        const std::size_t dot =
            index == 3U ? host.size() : host.find('.', start);
        if (dot == std::string_view::npos || dot <= start ||
            (index == 3U && host.find('.', start) != std::string_view::npos)) {
            return false;
        }
        const auto part = host.substr(start, dot - start);
        if (part.size() > 1U && part.front() == '0') {
            return false;
        }
        const auto parsed = parse_unsigned_text(part);
        if (!parsed.ok || parsed.value > 255U) {
            return false;
        }
        start = dot + 1U;
    }
    return true;
}

[[nodiscard]] bool listen_endpoints_conflict(
    const std::string_view lhs,
    const std::string_view rhs) noexcept {
    if (lhs != rhs) {
        return false;
    }
    const auto colon = lhs.rfind(':');
    return colon == std::string_view::npos || lhs.substr(colon + 1U) != "0";
}

[[nodiscard]] std::optional<std::string> parse_endpoint_field(
    const RawSection& section,
    const std::string_view name,
    std::vector<ConfigurationError>& errors,
    const bool allow_ephemeral_port = false) {
    const auto text = parse_identity_field(section, name, errors);
    if (!text) {
        return std::nullopt;
    }
    const auto colon = text->rfind(':');
    if (colon == std::string::npos || colon == 0U ||
        colon + 1U >= text->size()) {
        const auto* field = find_field(section, name);
        add_error(
            errors,
            ConfigurationErrorCode::InvalidValue,
            field == nullptr ? section.line : field->line,
            section.label,
            std::string{name},
            "endpoint must have 'host:port' format");
        return std::nullopt;
    }
    const auto port = parse_unsigned_text(
        std::string_view{*text}.substr(colon + 1U));
    const std::uint64_t minimum_port = allow_ephemeral_port ? 0U : 1U;
    if (!port.ok || port.value < minimum_port || port.value > 65'535U) {
        const auto* field = find_field(section, name);
        add_error(
            errors,
            ConfigurationErrorCode::InvalidValue,
            field == nullptr ? section.line : field->line,
            section.label,
            std::string{name},
            allow_ephemeral_port ? "endpoint port must be in 0..65535"
                                 : "endpoint port must be in 1..65535");
        return std::nullopt;
    }
    return text;
}

[[nodiscard]] std::uint64_t size_t_max_as_u64() noexcept {
    if constexpr (sizeof(std::size_t) >= sizeof(std::uint64_t)) {
        return std::numeric_limits<std::uint64_t>::max();
    } else {
        return static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max());
    }
}

void add_semantic_error(
    std::vector<ConfigurationError>& errors,
    const ConfigurationErrorCode code,
    const RawSection& section,
    const std::string_view field,
    std::string message) {
    const auto* source = find_field(section, field);
    add_error(
        errors,
        code,
        source == nullptr ? section.line : source->line,
        section.label,
        std::string{field},
        std::move(message));
}

using HashBufferWriter = support::BufferWriter;

}  // namespace

ConfigurationResult ConfigurationLoader::parse_yaml(const std::string_view text) {
    auto raw = parse_raw_yaml_document(text);
    ConfigurationResult result;
    result.errors = std::move(raw.errors);

    const std::initializer_list<std::string_view> sorx_required{
        "sorx_version",
        "account_id",
        "maximum_aggressive_venues",
        "ingress_capacity",
        "risk_generation",
    };
    const std::initializer_list<std::string_view> sorx_optional{
        "device_id",
        "maximum_active_parents",
        "execution_dedup_capacity",
        "completed_child_capacity",
        "completed_parent_capacity",
        "audit_payload_bytes",
    };
    const std::initializer_list<std::string_view> persistence_required{
        "journal_path",
        "commit_log_slots",
        "cancel_reserved_slots",
        "reconciliation_reserved_slots",
    };
    const std::initializer_list<std::string_view> persistence_optional{
        "checkpoint_path",
        "commit_log_path",
    };
    const std::initializer_list<std::string_view> daemon_required{
        "ingress_listen",
    };
    const std::initializer_list<std::string_view> daemon_optional{
        "metrics_listen",
        "management_listen",
        "state_directory",
        "coordinator_cpu",
        "io_cpu",
        "socket_busy_poll_us",
        "shutdown_drain_timeout_ms",
    };
    const std::initializer_list<std::string_view> instrument_required{
        "id",
        "symbol",
        "allowed",
        "maximum_parent_quantity",
        "maximum_child_quantity",
        "maximum_parent_notional",
        "maximum_child_notional",
        "minimum_price",
        "maximum_price",
        "maximum_open_parents",
        "maximum_open_children",
        "maximum_gross_outstanding",
    };
    const std::initializer_list<std::string_view> venue_required{
        "id",
        "name",
        "admin_state",
        "risk_allowed",
        "maximum_outstanding",
        "market_data_ingress_capacity",
        "order_entry_ingress_capacity",
        "cancel_egress_capacity",
        "normal_egress_capacity",
        "market_data_channel_id",
        "market_data_profile_id",
        "order_entry_profile_id",
        "market_data_profile",
        "market_data_session",
        "order_entry_profile",
        "order_entry_session",
        "dictionary_identity",
        "sender_comp_id",
        "target_comp_id",
    };
    const std::initializer_list<std::string_view> venue_optional{
        "credential_reference",
        "market_data_endpoint",
        "order_entry_endpoint",
        "glimpse_endpoint",
        "glimpse_username",
        "glimpse_password",
        "glimpse_password_env",
        "multicast_interface",
        "maximum_quote_age_ms",
        "quickfix_settings_path",
        "quickfix_store_path",
        "quickfix_dictionary_path",
        "order_entry_session_epoch",
    };
    const std::initializer_list<std::string_view> route_optional{
        "market_data_locate",
    };
    const std::initializer_list<std::string_view> route_required{
        "instrument_id",
        "venue_id",
        "wire_symbol",
        "price_numerator",
        "price_denominator",
        "quantity_numerator",
        "quantity_denominator",
        "aggressive_ioc",
        "passive_gtc",
        "allocation_cap",
        "aggressive_priority",
        "passive_priority",
        "configured_latency_ns",
    };

    validate_fields(raw.sorx, sorx_required, sorx_optional, result.errors);
    if (raw.persistence.has_value()) {
        validate_fields(
            *raw.persistence,
            persistence_required,
            persistence_optional,
            result.errors);
    }
    if (raw.daemon.has_value()) {
        validate_fields(
            *raw.daemon, daemon_required, daemon_optional, result.errors);
    }
    for (const auto& section : raw.instruments) {
        validate_fields(section, instrument_required, {"algorithm"}, result.errors);
    }
    for (const auto& section : raw.venues) {
        validate_fields(section, venue_required, venue_optional, result.errors);
    }
    for (const auto& section : raw.routes) {
        validate_fields(section, route_required, route_optional, result.errors);
    }

    if (!raw.has_instruments_block || raw.instruments.empty()) {
        add_error(
            result.errors,
            ConfigurationErrorCode::MissingField,
            0,
            "document",
            "instruments",
            "at least one entry under 'instruments:' is required");
    }
    if (!raw.has_venues_block || raw.venues.empty()) {
        add_error(
            result.errors,
            ConfigurationErrorCode::MissingField,
            0,
            "document",
            "venues",
            "at least one entry under 'venues:' is required");
    }
    if (!raw.has_routes_block || raw.routes.empty()) {
        add_error(
            result.errors,
            ConfigurationErrorCode::MissingField,
            0,
            "document",
            "routes",
            "at least one entry under 'routes:' is required");
    }

    std::optional<std::uint32_t> schema_version;
    const auto schema = parse_unsigned_field(
        raw.sorx,
        "sorx_version",
        1,
        std::numeric_limits<std::uint32_t>::max(),
        result.errors);
    const auto account_id =
        parse_identity_field(raw.sorx, "account_id", result.errors);
    std::optional<std::string> device_id;
    if (find_field(raw.sorx, "device_id") != nullptr) {
        device_id = parse_identity_field(raw.sorx, "device_id", result.errors);
    }
    const auto maximum = parse_unsigned_field(
        raw.sorx,
        "maximum_aggressive_venues",
        1,
        size_t_max_as_u64(),
        result.errors);
    const auto ingress = parse_unsigned_field(
        raw.sorx,
        "ingress_capacity",
        1,
        size_t_max_as_u64(),
        result.errors);
    KernelCapacities capacities;
    const auto read_capacity = [&](const char* key, std::size_t& target,
                                   std::uint64_t minimum, std::uint64_t maximum_value) {
        if (find_field(raw.sorx, key)) {
            if (const auto value = parse_unsigned_field(raw.sorx, key, minimum,
                                                         maximum_value, result.errors)) {
                target = static_cast<std::size_t>(*value);
            }
        }
    };
    read_capacity("maximum_active_parents", capacities.parents, 1, KernelCapacities::maximum_parents);
    read_capacity("execution_dedup_capacity", capacities.executions, 1, size_t_max_as_u64());
    read_capacity("completed_child_capacity", capacities.archived_children, 0, size_t_max_as_u64());
    read_capacity("completed_parent_capacity", capacities.completed_parents, 0, size_t_max_as_u64());
    read_capacity("audit_payload_bytes", capacities.audit_payload_bytes, 1,
                  KernelCapacities::maximum_audit_payload_bytes);
    const auto risk_generation = parse_unsigned_field(
        raw.sorx,
        "risk_generation",
        1,
        std::numeric_limits<std::uint64_t>::max(),
        result.errors);
    if (schema) {
        schema_version = static_cast<std::uint32_t>(*schema);
        if (*schema_version != 1U) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                raw.sorx,
                "sorx_version",
                "only sorx_version: 1 is supported");
        }
    }
    std::optional<std::size_t> maximum_aggressive_venues;
    if (maximum) {
        maximum_aggressive_venues = static_cast<std::size_t>(*maximum);
    }
    std::optional<std::size_t> ingress_capacity;
    if (ingress) {
        ingress_capacity = static_cast<std::size_t>(*ingress);
    }

    std::optional<PersistenceConfiguration> persistence;
    if (raw.persistence.has_value()) {
        const auto& section = *raw.persistence;
        const auto journal =
            parse_identity_field(section, "journal_path", result.errors);
        std::optional<std::string> checkpoint;
        if (find_field(section, "checkpoint_path") != nullptr) {
            checkpoint = parse_identity_field(
                section, "checkpoint_path", result.errors);
        }
        std::optional<std::string> commit_log;
        if (find_field(section, "commit_log_path") != nullptr) {
            commit_log = parse_identity_field(
                section, "commit_log_path", result.errors);
        }
        const auto total_slots = parse_unsigned_field(
            section, "commit_log_slots", 4, size_t_max_as_u64(), result.errors);
        const auto cancel_slots = parse_unsigned_field(
            section,
            "cancel_reserved_slots",
            1,
            size_t_max_as_u64(),
            result.errors);
        const auto reconcile_slots = parse_unsigned_field(
            section,
            "reconciliation_reserved_slots",
            1,
            size_t_max_as_u64(),
            result.errors);
        if (journal && total_slots && cancel_slots && reconcile_slots) {
            if (*cancel_slots > *total_slots ||
                *reconcile_slots >= *total_slots - *cancel_slots) {
                add_semantic_error(
                    result.errors,
                    ConfigurationErrorCode::InvalidValue,
                    section,
                    "commit_log_slots",
                    "commit_log_slots must leave at least 1 normal slot beyond cancel and reconciliation reserves");
            } else {
                persistence = PersistenceConfiguration{
                    *journal,
                    checkpoint,
                    commit_log,
                    static_cast<std::size_t>(*total_slots),
                    static_cast<std::size_t>(*cancel_slots),
                    static_cast<std::size_t>(*reconcile_slots),
                };
            }
        }
    }

    std::optional<DaemonConfiguration> daemon;
    if (raw.daemon.has_value()) {
        const auto& section = *raw.daemon;
        const auto ingress_listen = parse_endpoint_field(
            section, "ingress_listen", result.errors, true);
        std::optional<std::string> metrics_listen;
        if (find_field(section, "metrics_listen") != nullptr) {
            metrics_listen = parse_endpoint_field(
                section, "metrics_listen", result.errors, true);
        }
        std::optional<std::string> management_listen;
        if (find_field(section, "management_listen") != nullptr) {
            management_listen = parse_endpoint_field(
                section, "management_listen", result.errors, true);
            if (management_listen.has_value()) {
                const auto colon = management_listen->rfind(':');
                const auto host =
                    std::string_view{*management_listen}.substr(0U, colon);
                if (!is_ipv4_loopback_host(host)) {
                    add_semantic_error(
                        result.errors,
                        ConfigurationErrorCode::InvalidValue,
                        section,
                        "management_listen",
                        "management_listen must bind a loopback address (127.x.x.x or localhost)");
                }
            }
        }
        std::optional<std::string> state_directory;
        if (find_field(section, "state_directory") != nullptr) {
            state_directory = parse_identity_field(
                section, "state_directory", result.errors);
        }
        std::optional<std::uint32_t> coordinator_cpu;
        if (find_field(section, "coordinator_cpu") != nullptr) {
            if (const auto parsed = parse_unsigned_field(
                    section, "coordinator_cpu", 0U, 1'023U, result.errors)) {
                coordinator_cpu = static_cast<std::uint32_t>(*parsed);
            }
        }
        std::optional<std::uint32_t> io_cpu;
        if (find_field(section, "io_cpu") != nullptr) {
            if (const auto parsed = parse_unsigned_field(
                    section, "io_cpu", 0U, 1'023U, result.errors)) {
                io_cpu = static_cast<std::uint32_t>(*parsed);
            }
        }
        std::optional<std::uint32_t> socket_busy_poll_us;
        if (find_field(section, "socket_busy_poll_us") != nullptr) {
            if (const auto parsed = parse_unsigned_field(
                    section,
                    "socket_busy_poll_us",
                    0U,
                    1'000'000U,
                    result.errors)) {
                socket_busy_poll_us = static_cast<std::uint32_t>(*parsed);
            }
        }
        std::uint32_t shutdown_drain_timeout_ms = 2'000U;
        if (find_field(section, "shutdown_drain_timeout_ms") != nullptr) {
            if (const auto parsed = parse_unsigned_field(
                    section,
                    "shutdown_drain_timeout_ms",
                    1U,
                    60'000U,
                    result.errors)) {
                shutdown_drain_timeout_ms = static_cast<std::uint32_t>(*parsed);
            }
        }
        if (ingress_listen) {
            bool conflict = false;
            if (metrics_listen &&
                listen_endpoints_conflict(*metrics_listen, *ingress_listen)) {
                add_semantic_error(
                    result.errors,
                    ConfigurationErrorCode::DuplicateIdentity,
                    section,
                    "metrics_listen",
                    "metrics_listen must differ from ingress_listen");
                conflict = true;
            }
            if (management_listen &&
                listen_endpoints_conflict(
                    *management_listen, *ingress_listen)) {
                add_semantic_error(
                    result.errors,
                    ConfigurationErrorCode::DuplicateIdentity,
                    section,
                    "management_listen",
                    "management_listen must differ from ingress_listen");
                conflict = true;
            }
            if (management_listen && metrics_listen &&
                listen_endpoints_conflict(
                    *management_listen, *metrics_listen)) {
                add_semantic_error(
                    result.errors,
                    ConfigurationErrorCode::DuplicateIdentity,
                    section,
                    "management_listen",
                    "management_listen must differ from metrics_listen");
                conflict = true;
            }
            if (!conflict) {
                daemon = DaemonConfiguration{
                    *ingress_listen,
                    metrics_listen,
                    management_listen,
                    state_directory,
                    coordinator_cpu,
                    io_cpu,
                    socket_busy_poll_us,
                    shutdown_drain_timeout_ms,
                };
            }
        }
    }

    std::vector<InstrumentConfiguration> instruments;
    std::vector<InstrumentAlgorithm> algorithms;
    std::map<InstrumentId, std::size_t> instrument_indexes;
    std::map<InstrumentId, const RawSection*> instrument_sources;
    std::map<std::string, InstrumentId> instrument_symbols;
    for (const auto& section : raw.instruments) {
        const auto raw_id = parse_unsigned_field(
            section,
            "id",
            1,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto symbol =
            parse_identity_field(section, "symbol", result.errors);
        const auto allowed =
            parse_bool_field(section, "allowed", result.errors);
        const auto maximum_parent_quantity = parse_unsigned_field(
            section,
            "maximum_parent_quantity",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto maximum_child_quantity = parse_unsigned_field(
            section,
            "maximum_child_quantity",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto maximum_parent_notional = parse_unsigned_field(
            section,
            "maximum_parent_notional",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto maximum_child_notional = parse_unsigned_field(
            section,
            "maximum_child_notional",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto minimum_price = parse_signed_field(
            section,
            "minimum_price",
            1,
            std::numeric_limits<std::int64_t>::max(),
            result.errors);
        const auto maximum_price = parse_signed_field(
            section,
            "maximum_price",
            1,
            std::numeric_limits<std::int64_t>::max(),
            result.errors);
        const auto maximum_open_parents = parse_unsigned_field(
            section,
            "maximum_open_parents",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto maximum_open_children = parse_unsigned_field(
            section,
            "maximum_open_children",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto maximum_gross_outstanding = parse_unsigned_field(
            section,
            "maximum_gross_outstanding",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);

        if (!raw_id || !symbol || !allowed.has_value() ||
            !maximum_parent_quantity || !maximum_child_quantity ||
            !maximum_parent_notional || !maximum_child_notional ||
            !minimum_price || !maximum_price || !maximum_open_parents ||
            !maximum_open_children || !maximum_gross_outstanding) {
            continue;
        }
        const InstrumentId id{static_cast<std::uint32_t>(*raw_id)};

        if (const auto* field = find_field(section, "algorithm")) {
            if (field->value == "price_priority") {
                algorithms.push_back({id, RoutingAlgorithm::PricePriority});
            } else if (field->value == "adaptive") {
                algorithms.push_back({id, RoutingAlgorithm::Adaptive});
            } else {
                add_error(result.errors, ConfigurationErrorCode::InvalidValue, field->line,
                          section.label, "algorithm", "expected price_priority or adaptive");
            }
        }

        if (*maximum_child_quantity > *maximum_parent_quantity) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                section,
                "maximum_child_quantity",
                "maximum child quantity cannot exceed maximum parent quantity");
        }
        if (*maximum_child_notional > *maximum_parent_notional) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                section,
                "maximum_child_notional",
                "maximum child notional cannot exceed maximum parent notional");
        }
        if (*minimum_price > *maximum_price) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                section,
                "maximum_price",
                "maximum price must not be below minimum price");
        }
        if (*maximum_gross_outstanding < *maximum_parent_quantity) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                section,
                "maximum_gross_outstanding",
                "gross outstanding limit must cover one maximum parent");
        }
        if (!checked_notional(
                Price{*maximum_price}, Quantity{*maximum_parent_quantity})) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::Overflow,
                section,
                "maximum_parent_quantity",
                "maximum price times maximum parent quantity overflows notional");
        }
        if (!checked_notional(
                Price{*maximum_price}, Quantity{*maximum_child_quantity})) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::Overflow,
                section,
                "maximum_child_quantity",
                "maximum price times maximum child quantity overflows notional");
        }

        if (instrument_indexes.contains(id)) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::DuplicateIdentity,
                section,
                "id",
                "instrument ID is duplicated");
            continue;
        }
        const auto [symbol_it, symbol_inserted] =
            instrument_symbols.emplace(*symbol, id);
        if (!symbol_inserted && symbol_it->second != id) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::DuplicateIdentity,
                section,
                "symbol",
                "canonical instrument symbol is duplicated");
        }

        InstrumentRiskLimit risk{
            id,
            *allowed,
            Quantity{*maximum_parent_quantity},
            Quantity{*maximum_child_quantity},
            Notional{*maximum_parent_notional},
            Notional{*maximum_child_notional},
            Price{*minimum_price},
            Price{*maximum_price},
            *maximum_open_parents,
            *maximum_open_children,
            Quantity{*maximum_gross_outstanding},
        };
        instrument_indexes.emplace(id, instruments.size());
        instrument_sources.emplace(id, &section);
        instruments.push_back(InstrumentConfiguration{id, *symbol, risk});
    }

    std::vector<VenueConfiguration> venues;
    std::map<VenueId, std::size_t> venue_indexes;
    std::map<VenueId, const RawSection*> venue_sources;
    std::map<std::string, VenueId> venue_names;
    std::map<ChannelId, VenueId> channel_ids;
    std::map<std::string, VenueId> market_data_sessions;
    std::map<std::string, VenueId> order_entry_sessions;
    for (const auto& section : raw.venues) {
        const auto raw_id = parse_unsigned_field(
            section,
            "id",
            1,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto name = parse_identity_field(section, "name", result.errors);
        const auto admin = parse_admin_field(section, result.errors);
        const auto risk_allowed =
            parse_bool_field(section, "risk_allowed", result.errors);
        const auto maximum_outstanding = parse_unsigned_field(
            section,
            "maximum_outstanding",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto md_ingress = parse_unsigned_field(
            section,
            "market_data_ingress_capacity",
            1,
            size_t_max_as_u64(),
            result.errors);
        const auto oe_ingress = parse_unsigned_field(
            section,
            "order_entry_ingress_capacity",
            1,
            size_t_max_as_u64(),
            result.errors);
        const auto cancel_egress = parse_unsigned_field(
            section,
            "cancel_egress_capacity",
            1,
            size_t_max_as_u64(),
            result.errors);
        const auto normal_egress = parse_unsigned_field(
            section,
            "normal_egress_capacity",
            1,
            size_t_max_as_u64(),
            result.errors);
        const auto channel = parse_unsigned_field(
            section,
            "market_data_channel_id",
            1,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto md_profile_id = parse_unsigned_field(
            section,
            "market_data_profile_id",
            1,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto oe_profile_id = parse_unsigned_field(
            section,
            "order_entry_profile_id",
            1,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto md_profile = parse_identity_field(
            section, "market_data_profile", result.errors);
        const auto md_session = parse_identity_field(
            section, "market_data_session", result.errors);
        const auto oe_profile = parse_identity_field(
            section, "order_entry_profile", result.errors);
        const auto oe_session = parse_identity_field(
            section, "order_entry_session", result.errors);
        const auto dictionary = parse_identity_field(
            section, "dictionary_identity", result.errors);
        const auto sender =
            parse_identity_field(section, "sender_comp_id", result.errors);
        const auto target =
            parse_identity_field(section, "target_comp_id", result.errors);
        std::optional<std::string> credential_reference;
        if (find_field(section, "credential_reference") != nullptr) {
            credential_reference = parse_identity_field(
                section, "credential_reference", result.errors);
        }
        std::optional<std::string> md_endpoint;
        if (find_field(section, "market_data_endpoint") != nullptr) {
            md_endpoint = parse_endpoint_field(
                section, "market_data_endpoint", result.errors);
        }
        std::optional<std::string> oe_endpoint;
        if (find_field(section, "order_entry_endpoint") != nullptr) {
            oe_endpoint = parse_endpoint_field(
                section, "order_entry_endpoint", result.errors);
        }
        std::optional<std::string> glimpse_endpoint;
        if (find_field(section, "glimpse_endpoint") != nullptr) {
            glimpse_endpoint = parse_endpoint_field(
                section, "glimpse_endpoint", result.errors);
        }
        std::optional<std::string> glimpse_username;
        if (find_field(section, "glimpse_username") != nullptr) {
            glimpse_username = parse_identity_field(
                section, "glimpse_username", result.errors);
        }
        std::optional<std::string> glimpse_password;
        if (find_field(section, "glimpse_password") != nullptr) {
            glimpse_password = parse_identity_field(
                section, "glimpse_password", result.errors);
        }
        std::optional<std::string> glimpse_password_env;
        if (find_field(section, "glimpse_password_env") != nullptr) {
            glimpse_password_env = parse_identity_field(
                section, "glimpse_password_env", result.errors);
        }
        if (find_field(section, "glimpse_password") != nullptr &&
            find_field(section, "glimpse_password_env") != nullptr) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                section,
                "glimpse_password_env",
                "glimpse_password and glimpse_password_env cannot both be set");
        }
        std::optional<std::string> multicast_interface;
        if (find_field(section, "multicast_interface") != nullptr) {
            multicast_interface = parse_identity_field(
                section, "multicast_interface", result.errors);
            if (multicast_interface &&
                !is_ipv4_address_text(*multicast_interface)) {
                add_semantic_error(
                    result.errors,
                    ConfigurationErrorCode::InvalidValue,
                    section,
                    "multicast_interface",
                    "multicast_interface must be a valid IPv4 address");
            }
        }
        std::optional<std::uint64_t> maximum_quote_age_ms;
        if (find_field(section, "maximum_quote_age_ms") != nullptr) {
            maximum_quote_age_ms = parse_unsigned_field(
                section,
                "maximum_quote_age_ms",
                1U,
                std::numeric_limits<std::uint64_t>::max() / 1'000'000ULL,
                result.errors);
        }
        std::optional<std::string> quickfix_settings_path;
        if (find_field(section, "quickfix_settings_path") != nullptr) {
            quickfix_settings_path = parse_identity_field(
                section, "quickfix_settings_path", result.errors);
        }
        std::optional<std::string> quickfix_store_path;
        if (find_field(section, "quickfix_store_path") != nullptr) {
            quickfix_store_path = parse_identity_field(
                section, "quickfix_store_path", result.errors);
        }
        std::optional<std::string> quickfix_dictionary_path;
        if (find_field(section, "quickfix_dictionary_path") != nullptr) {
            quickfix_dictionary_path = parse_identity_field(
                section, "quickfix_dictionary_path", result.errors);
        }
        std::optional<std::uint64_t> order_entry_session_epoch;
        if (find_field(section, "order_entry_session_epoch") != nullptr) {
            order_entry_session_epoch = parse_unsigned_field(
                section,
                "order_entry_session_epoch",
                1U,
                std::numeric_limits<std::uint64_t>::max(),
                result.errors);
        }

        if (!raw_id || !name || !admin || !risk_allowed.has_value() ||
            !maximum_outstanding || !md_ingress || !oe_ingress ||
            !cancel_egress || !normal_egress || !channel || !md_profile_id ||
            !oe_profile_id || !md_profile || !md_session || !oe_profile ||
            !oe_session || !dictionary || !sender || !target) {
            continue;
        }
        const VenueId id{static_cast<std::uint32_t>(*raw_id)};
        if (venue_indexes.contains(id)) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::DuplicateIdentity,
                section,
                "id",
                "venue ID is duplicated");
            continue;
        }
        const auto [name_it, name_inserted] = venue_names.emplace(*name, id);
        if (!name_inserted && name_it->second != id) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::DuplicateIdentity,
                section,
                "name",
                "venue name is duplicated");
        }
        const ChannelId channel_id{static_cast<std::uint32_t>(*channel)};
        const auto [channel_it, channel_inserted] =
            channel_ids.emplace(channel_id, id);
        if (!channel_inserted && channel_it->second != id) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::DuplicateIdentity,
                section,
                "market_data_channel_id",
                "market-data channel ID is duplicated");
        }
        const auto [md_session_it, md_session_inserted] =
            market_data_sessions.emplace(*md_session, id);
        if (!md_session_inserted && md_session_it->second != id) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::DuplicateIdentity,
                section,
                "market_data_session",
                "market-data session identity is duplicated");
        }
        const auto [oe_session_it, oe_session_inserted] =
            order_entry_sessions.emplace(*oe_session, id);
        if (!oe_session_inserted && oe_session_it->second != id) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::DuplicateIdentity,
                section,
                "order_entry_session",
                "order-entry session identity is duplicated");
        }

        VenueRiskLimit risk{id, *risk_allowed, Quantity{*maximum_outstanding}};
        VenueConfiguration venue{
            id,
            *name,
            *admin,
            risk,
            static_cast<std::size_t>(*md_ingress),
            static_cast<std::size_t>(*oe_ingress),
            static_cast<std::size_t>(*cancel_egress),
            static_cast<std::size_t>(*normal_egress),
            channel_id,
            ProfileId{static_cast<std::uint32_t>(*md_profile_id)},
            ProfileId{static_cast<std::uint32_t>(*oe_profile_id)},
            *md_profile,
            *md_session,
            *oe_profile,
            *oe_session,
            *dictionary,
            *sender,
            *target,
            credential_reference,
            md_endpoint,
            oe_endpoint,
            glimpse_endpoint,
            glimpse_username,
            glimpse_password,
            glimpse_password_env,
            multicast_interface,
            maximum_quote_age_ms,
            quickfix_settings_path,
            quickfix_store_path,
            quickfix_dictionary_path,
            order_entry_session_epoch,
        };
        venue_indexes.emplace(id, venues.size());
        venue_sources.emplace(id, &section);
        venues.push_back(std::move(venue));
    }

    std::vector<RouteConfig> routes;
    std::vector<RouteOperationalBinding> route_bindings;
    std::set<std::pair<InstrumentId, VenueId>> route_keys;
    std::set<InstrumentId> mapped_instruments;
    std::set<VenueId> mapped_venues;
    for (const auto& section : raw.routes) {
        const auto raw_instrument = parse_unsigned_field(
            section,
            "instrument_id",
            1,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto raw_venue = parse_unsigned_field(
            section,
            "venue_id",
            1,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto wire_symbol =
            parse_identity_field(section, "wire_symbol", result.errors);
        const auto price_numerator = parse_unsigned_field(
            section,
            "price_numerator",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto price_denominator = parse_unsigned_field(
            section,
            "price_denominator",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto quantity_numerator = parse_unsigned_field(
            section,
            "quantity_numerator",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto quantity_denominator = parse_unsigned_field(
            section,
            "quantity_denominator",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto aggressive =
            parse_bool_field(section, "aggressive_ioc", result.errors);
        const auto passive =
            parse_bool_field(section, "passive_gtc", result.errors);
        const auto allocation_cap = parse_unsigned_field(
            section,
            "allocation_cap",
            1,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        const auto aggressive_priority = parse_unsigned_field(
            section,
            "aggressive_priority",
            0,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto passive_priority = parse_unsigned_field(
            section,
            "passive_priority",
            0,
            std::numeric_limits<std::uint32_t>::max(),
            result.errors);
        const auto configured_latency = parse_unsigned_field(
            section,
            "configured_latency_ns",
            0,
            std::numeric_limits<std::uint64_t>::max(),
            result.errors);
        std::optional<std::uint16_t> market_data_locate;
        if (find_field(section, "market_data_locate") != nullptr) {
            if (const auto parsed = parse_unsigned_field(
                    section,
                    "market_data_locate",
                    1U,
                    std::numeric_limits<std::uint16_t>::max(),
                    result.errors)) {
                market_data_locate = static_cast<std::uint16_t>(*parsed);
            }
        }

        if (!raw_instrument || !raw_venue) {
            continue;
        }
        const InstrumentId instrument{static_cast<std::uint32_t>(*raw_instrument)};
        const VenueId venue{static_cast<std::uint32_t>(*raw_venue)};
        const auto instrument_it = instrument_indexes.find(instrument);
        const auto venue_it = venue_indexes.find(venue);
        if (instrument_it == instrument_indexes.end()) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::UnmappedReference,
                section,
                "instrument_id",
                "route references an undefined instrument");
        }
        if (venue_it == venue_indexes.end()) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::UnmappedReference,
                section,
                "venue_id",
                "route references an undefined venue");
        }
        if (!wire_symbol || !price_numerator || !price_denominator ||
            !quantity_numerator || !quantity_denominator ||
            !aggressive.has_value() || !passive.has_value() ||
            !allocation_cap || !aggressive_priority || !passive_priority ||
            !configured_latency || instrument_it == instrument_indexes.end() ||
            venue_it == venue_indexes.end()) {
            continue;
        }

        const auto price_conversion =
            RationalConversion::create(*price_numerator, *price_denominator);
        const auto quantity_conversion = RationalConversion::create(
            *quantity_numerator, *quantity_denominator);
        if (!price_conversion) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::Overflow,
                section,
                "price_numerator",
                "price conversion cannot be represented safely");
        }
        if (!quantity_conversion) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::Overflow,
                section,
                "quantity_numerator",
                "quantity conversion cannot be represented safely");
        }
        if (!price_conversion || !quantity_conversion) {
            continue;
        }
        if (!*aggressive && !*passive) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                section,
                "aggressive_ioc",
                "route must support at least one routing intent");
        }

        const auto& instrument_config = instruments[instrument_it->second];
        const auto& venue_config = venues[venue_it->second];
        const auto require_exact_price =
            [&](const Price value, const std::string_view field) {
                if (!price_conversion->convert_exact(value)) {
                    add_semantic_error(
                        result.errors,
                        ConfigurationErrorCode::InexactConversion,
                        section,
                        field,
                        "configured canonical price is inexact for the venue conversion");
                }
            };
        const auto require_exact_quantity =
            [&](const Quantity value, const std::string_view field) {
                if (!quantity_conversion->convert_exact(value)) {
                    add_semantic_error(
                        result.errors,
                        ConfigurationErrorCode::InexactConversion,
                        section,
                        field,
                        "configured canonical quantity is inexact for the venue conversion");
                }
            };
        require_exact_price(
            instrument_config.risk.minimum_price, "price_denominator");
        require_exact_price(
            instrument_config.risk.maximum_price, "price_denominator");
        require_exact_quantity(
            instrument_config.risk.maximum_parent_quantity,
            "quantity_denominator");
        require_exact_quantity(
            instrument_config.risk.maximum_child_quantity,
            "quantity_denominator");
        require_exact_quantity(
            instrument_config.risk.maximum_gross_outstanding,
            "quantity_denominator");
        require_exact_quantity(
            venue_config.risk.maximum_outstanding, "quantity_denominator");
        require_exact_quantity(Quantity{*allocation_cap}, "allocation_cap");

        if (*allocation_cap >
            instrument_config.risk.maximum_child_quantity.units) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                section,
                "allocation_cap",
                "route allocation cap exceeds instrument child risk limit");
        }
        if (*allocation_cap > venue_config.risk.maximum_outstanding.units) {
            add_semantic_error(
                result.errors,
                ConfigurationErrorCode::InvalidValue,
                section,
                "allocation_cap",
                "route allocation cap exceeds venue outstanding limit");
        }
        if (!route_keys.emplace(instrument, venue).second) {
            add_error(
                result.errors,
                ConfigurationErrorCode::DuplicateIdentity,
                section.line,
                section.label,
                {},
                "instrument-to-venue route is duplicated");
        }

        routes.push_back(RouteConfig{
            venue,
            instrument,
            venue_config.name,
            instrument_config.canonical_symbol,
            *wire_symbol,
            *price_conversion,
            *quantity_conversion,
            VenueCapabilities{*aggressive, *passive},
            Quantity{*allocation_cap},
            static_cast<std::uint32_t>(*aggressive_priority),
            static_cast<std::uint32_t>(*passive_priority),
            *configured_latency,
            venue_config.admin_state,
        });
        if (market_data_locate.has_value()) {
            route_bindings.push_back(RouteOperationalBinding{
                instrument,
                venue,
                market_data_locate,
            });
        }
        mapped_instruments.insert(instrument);
        mapped_venues.insert(venue);
    }

    for (const auto& instrument : instruments) {
        if (!mapped_instruments.contains(instrument.id)) {
            const auto* section = instrument_sources.at(instrument.id);
            add_error(
                result.errors,
                ConfigurationErrorCode::UnmappedReference,
                section->line,
                section->label,
                {},
                "instrument has no valid venue route");
        }
    }
    for (const auto& venue : venues) {
        if (!mapped_venues.contains(venue.id)) {
            const auto* section = venue_sources.at(venue.id);
            add_error(
                result.errors,
                ConfigurationErrorCode::UnmappedReference,
                section->line,
                section->label,
                {},
                "venue has no valid instrument route");
        }
    }

    if (maximum_aggressive_venues &&
        *maximum_aggressive_venues > venues.size()) {
        add_semantic_error(
            result.errors,
            ConfigurationErrorCode::InvalidValue,
            raw.sorx,
            "maximum_aggressive_venues",
            "maximum aggressive venues exceeds configured venue count");
    }

    if (!routes.empty()) {
        RouteRib rib;
        std::vector<RouteValidationError> rib_errors;
        if (!rib.replace_all(routes, rib_errors)) {
            for (const auto& error : rib_errors) {
                add_error(
                    result.errors,
                    ConfigurationErrorCode::RouteValidation,
                    0,
                    "route-rib",
                    {},
                    error.message);
            }
        } else {
            routes.assign(rib.routes().begin(), rib.routes().end());
        }
    }

    std::sort(
        instruments.begin(),
        instruments.end(),
        [](const InstrumentConfiguration& lhs,
           const InstrumentConfiguration& rhs) { return lhs.id < rhs.id; });
    std::sort(
        venues.begin(),
        venues.end(),
        [](const VenueConfiguration& lhs, const VenueConfiguration& rhs) {
            return lhs.id < rhs.id;
        });

    if (!result.errors.empty() || !schema_version || !account_id ||
        !maximum_aggressive_venues || !ingress_capacity || !risk_generation) {
        return result;
    }

    RiskConfiguration risk;
    risk.generation = *risk_generation;
    risk.instruments.reserve(instruments.size());
    for (const auto& instrument : instruments) {
        risk.instruments.push_back(instrument.risk);
    }
    risk.venues.reserve(venues.size());
    for (const auto& venue : venues) {
        risk.venues.push_back(venue.risk);
    }

    ValidatedConfiguration configuration;
    configuration.schema_version = *schema_version;
    configuration.account_id = *account_id;
    configuration.device_id = device_id;
    configuration.ingress_capacity = *ingress_capacity;
    configuration.core = CoreConfiguration{
        std::move(risk),
        *maximum_aggressive_venues,
        std::move(algorithms),
        capacities,
    };
    std::sort(
        route_bindings.begin(),
        route_bindings.end(),
        [](const RouteOperationalBinding& lhs,
           const RouteOperationalBinding& rhs) {
            return std::tie(lhs.instrument, lhs.venue) <
                   std::tie(rhs.instrument, rhs.venue);
        });
    configuration.instruments = std::move(instruments);
    configuration.venues = std::move(venues);
    configuration.routes = std::move(routes);
    configuration.route_bindings = std::move(route_bindings);
    configuration.persistence = std::move(persistence);
    configuration.daemon = std::move(daemon);
    configuration.route_critical_hash =
        compute_route_critical_hash(configuration);
    configuration.route_critical_hash_hex =
        sha256_hex(configuration.route_critical_hash);
    result.configuration = std::move(configuration);
    return result;
}

ConfigurationResult ConfigurationLoader::load_yaml_file(
    const std::filesystem::path& path) {
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        ConfigurationResult result;
        add_error(
            result.errors,
            ConfigurationErrorCode::Io,
            0,
            path.string(),
            {},
            "unable to open configuration file");
        return result;
    }
    const std::string text{
        std::istreambuf_iterator<char>{input},
        std::istreambuf_iterator<char>{},
    };
    if (!input.eof() && input.fail()) {
        ConfigurationResult result;
        add_error(
            result.errors,
            ConfigurationErrorCode::Io,
            0,
            path.string(),
            {},
            "failed while reading configuration file");
        return result;
    }
    return parse_yaml(text);
}

Sha256Digest compute_route_critical_hash(
    const ValidatedConfiguration& configuration) {
    HashBufferWriter writer;
    writer.put_string_u64("SORX_ROUTE_CRITICAL_TYPED_MODEL");
    writer.put_u32(1U);
    writer.put_u32(configuration.schema_version);
    writer.put_string_u64(configuration.account_id);
    writer.put_u64(static_cast<std::uint64_t>(configuration.ingress_capacity));
    writer.put_u64(static_cast<std::uint64_t>(
        configuration.core.maximum_aggressive_venues));
    writer.put_u64(configuration.core.risk.generation);
    writer.put_u64(configuration.core.capacities.parents);
    writer.put_u64(configuration.core.capacities.executions);
    writer.put_u64(configuration.core.capacities.archived_children);
    writer.put_u64(configuration.core.capacities.completed_parents);
    writer.put_u64(configuration.core.capacities.audit_payload_bytes);

    auto assignments = configuration.core.algorithms;
    std::sort(assignments.begin(), assignments.end(), [](const auto& a, const auto& b) {
        return a.instrument < b.instrument;
    });
    writer.put_u64(static_cast<std::uint64_t>(assignments.size()));
    for (const auto& assignment : assignments) {
        writer.put_u32(assignment.instrument.value());
        writer.put_u32(static_cast<std::uint32_t>(assignment.algorithm));
    }

    std::vector<const InstrumentConfiguration*> instruments;
    instruments.reserve(configuration.instruments.size());
    for (const auto& instrument : configuration.instruments) {
        instruments.push_back(&instrument);
    }
    std::sort(
        instruments.begin(),
        instruments.end(),
        [](const auto* lhs, const auto* rhs) { return lhs->id < rhs->id; });
    writer.put_u64(static_cast<std::uint64_t>(instruments.size()));
    for (const auto* instrument : instruments) {
        writer.put_u32(instrument->id.value());
        writer.put_string_u64(instrument->canonical_symbol);
        writer.put_bool(instrument->risk.allowed);
        writer.put_u64(instrument->risk.maximum_parent_quantity.units);
        writer.put_u64(instrument->risk.maximum_child_quantity.units);
        writer.put_u64(instrument->risk.maximum_parent_notional.units);
        writer.put_u64(instrument->risk.maximum_child_notional.units);
        writer.put_i64(instrument->risk.minimum_price.units);
        writer.put_i64(instrument->risk.maximum_price.units);
        writer.put_u64(instrument->risk.maximum_open_parents);
        writer.put_u64(instrument->risk.maximum_open_children);
        writer.put_u64(instrument->risk.maximum_gross_outstanding.units);
    }

    std::vector<const VenueConfiguration*> venues;
    venues.reserve(configuration.venues.size());
    for (const auto& venue : configuration.venues) {
        venues.push_back(&venue);
    }
    std::sort(
        venues.begin(),
        venues.end(),
        [](const auto* lhs, const auto* rhs) { return lhs->id < rhs->id; });
    writer.put_u64(static_cast<std::uint64_t>(venues.size()));
    for (const auto* venue : venues) {
        writer.put_u32(venue->id.value());
        writer.put_string_u64(venue->name);
        writer.put_u8(static_cast<std::uint8_t>(venue->admin_state));
        writer.put_bool(venue->risk.allowed);
        writer.put_u64(venue->risk.maximum_outstanding.units);
        writer.put_u64(
            static_cast<std::uint64_t>(venue->market_data_ingress_capacity));
        writer.put_u64(
            static_cast<std::uint64_t>(venue->order_entry_ingress_capacity));
        writer.put_u64(static_cast<std::uint64_t>(venue->cancel_egress_capacity));
        writer.put_u64(static_cast<std::uint64_t>(venue->normal_egress_capacity));
        writer.put_u32(venue->market_data_channel_id.value());
        writer.put_u32(venue->market_data_profile_id.value());
        writer.put_u32(venue->order_entry_profile_id.value());
        writer.put_string_u64(venue->market_data_profile);
        writer.put_string_u64(venue->market_data_session_identity);
        writer.put_string_u64(venue->order_entry_profile);
        writer.put_string_u64(venue->order_entry_session_identity);
        writer.put_string_u64(venue->dictionary_identity);
        writer.put_string_u64(venue->sender_comp_id);
        writer.put_string_u64(venue->target_comp_id);
    }

    std::vector<const RouteConfig*> routes;
    routes.reserve(configuration.routes.size());
    for (const auto& route : configuration.routes) {
        routes.push_back(&route);
    }
    std::sort(
        routes.begin(),
        routes.end(),
        [](const auto* lhs, const auto* rhs) {
            return std::tie(lhs->instrument, lhs->venue, lhs->wire_symbol) <
                   std::tie(rhs->instrument, rhs->venue, rhs->wire_symbol);
        });
    writer.put_u64(static_cast<std::uint64_t>(routes.size()));
    for (const auto* route : routes) {
        writer.put_u32(route->instrument.value());
        writer.put_u32(route->venue.value());
        writer.put_string_u64(route->canonical_symbol);
        writer.put_string_u64(route->venue_name);
        writer.put_string_u64(route->wire_symbol);
        writer.put_u64(route->price_conversion.numerator());
        writer.put_u64(route->price_conversion.denominator());
        writer.put_u64(route->quantity_conversion.numerator());
        writer.put_u64(route->quantity_conversion.denominator());
        writer.put_bool(route->capabilities.aggressive_ioc);
        writer.put_bool(route->capabilities.passive_gtc);
        writer.put_u64(route->allocation_cap.units);
        writer.put_u32(route->aggressive_priority);
        writer.put_u32(route->passive_priority);
        writer.put_u64(route->configured_latency_ns);
        writer.put_u8(static_cast<std::uint8_t>(route->admin_state));
    }

    support::Sha256 hash;
    hash.update(writer.bytes());
    return hash.finish_u8();
}

std::string sha256_hex(const Sha256Digest& digest) {
    return support::to_hex_lower(digest);
}

}  // namespace sorx::config
