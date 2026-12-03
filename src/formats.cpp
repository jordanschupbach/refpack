#include "formats.hpp"

#include <algorithm>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace refpack {
namespace {
bool whitespace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

// Joins lines that a bibliography wrapped for layout. A line break followed by
// indentation becomes one space. Unindented line breaks, which refpack writes for
// multiline values, are kept so that exports round-trip.
std::string unwrap(std::string_view text) {
    std::string result;
    std::size_t i = 0;
    while (i < text.size()) {
        const bool crlf = text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n';
        if (text[i] != '\n' && !crlf) {
            result += text[i++];
            continue;
        }
        const auto line = i + (crlf ? 2 : 1);
        auto indent = line;
        while (indent < text.size() && (text[indent] == ' ' || text[indent] == '\t')) ++indent;
        if (indent == line || (!result.empty() && result.back() == '\n')) {
            // Keep unindented breaks, and blank lines between paragraphs, without the indentation.
            result.append(text.substr(i, line - i));
        } else {
            while (!result.empty() && (result.back() == ' ' || result.back() == '\t')) result.pop_back();
            if (!result.empty()) result += ' ';
        }
        i = indent;
    }
    return result;
}

class Parser {
public:
    explicit Parser(std::string_view source) : source_(source) {
        if (source_.starts_with("\xef\xbb\xbf")) position_ = 3;
    }

    std::vector<Reference> parse(bool mixed) {
        std::vector<Reference> entries;
        while (position_ < source_.size()) {
            while (peek() == ' ' || peek() == '\t') ++position_;
            if (peek() == '@') {
                if (auto entry = bibtex()) entries.push_back(std::move(*entry));
                continue;
            }
            constexpr std::string_view citation = "\\citation(";
            if (mixed && source_.substr(position_).starts_with(citation)) {
                position_ += citation.size();
                entries.push_back(record({}, ')', true));
                continue;
            }
            // BibTeX permits comments outside entries. MEPML may contain ordinary document text.
            auto newline = source_.find('\n', position_);
            position_ = newline == source_.npos ? source_.size() : newline + 1;
        }
        return entries;
    }

private:
    std::string_view source_;
    std::size_t position_ = 0;
    Fields macros_ = {
        {"jan", "January"}, {"feb", "February"}, {"mar", "March"},
        {"apr", "April"}, {"may", "May"}, {"jun", "June"},
        {"jul", "July"}, {"aug", "August"}, {"sep", "September"},
        {"oct", "October"}, {"nov", "November"}, {"dec", "December"},
    };

    [[noreturn]] void fail(std::string_view message) const {
        auto line = std::ranges::count(source_.substr(0, position_), '\n') + 1;
        throw std::runtime_error("Line " + std::to_string(line) + ": " + std::string(message));
    }

    char peek() const {
        if (position_ == source_.size()) return '\0';
        if (source_[position_] == '\0') fail("Unexpected NUL in bibliography");
        return source_[position_];
    }

    void space() {
        while (true) {
            if (whitespace(peek())) ++position_;
            else if (peek() == '%') {
                while (peek() && peek() != '\n') ++position_;
            } else {
                return;
            }
        }
    }

    bool take(char c) {
        if (peek() != c) return false;
        ++position_;
        return true;
    }

    void expect(char c) {
        if (!take(c)) fail(std::string("Expected '") + c + "'");
    }

    std::string name() {
        const auto begin = position_;
        while (peek() && valid_name(source_.substr(position_, 1))) ++position_;
        if (begin == position_) fail("Expected a name");
        return lower(source_.substr(begin, position_ - begin));
    }

    std::string enclosed(char close) {
        const auto begin = position_;
        unsigned depth = 0;
        while (const char c = peek()) {
            if (c == close && depth == 0) {
                auto value = source_.substr(begin, position_ - begin);
                ++position_;
                return std::string(value);
            }
            ++position_;
            if (c == '\\' && peek()) ++position_;
            else if (c == '{') ++depth;
            else if (c == '}') {
                if (depth == 0) fail("Unbalanced brace in value");
                --depth;
            }
        }
        fail("Unclosed value");
    }

    std::string value(char close, bool mepml) {
        std::string result;
        do {
            space();
            if (take('{')) result += unwrap(enclosed('}'));
            else if (take('"')) result += unwrap(enclosed('"'));
            else {
                const auto begin = position_;
                while (peek() && peek() != ',' && peek() != close
                       && (mepml || (peek() != '#' && !whitespace(peek()) && peek() != '%'))) {
                    ++position_;
                }
                std::string token = trim(source_.substr(begin, position_ - begin));
                if (token.empty()) fail("Expected a value");
                auto macro = macros_.find(lower(token));
                result += !mepml && macro != macros_.end() ? macro->second : token;
            }
            space();
        } while (!mepml && take('#'));
        return result;
    }

    void comment(char opening, char closing) {
        unsigned depth = 1;
        unsigned braces = 0;
        while (const char c = peek()) {
            ++position_;
            if (c == '\\' && peek()) ++position_;
            else if (opening == '(' && c == '{') ++braces;
            else if (opening == '(' && c == '}' && braces) --braces;
            else if (!braces && c == opening) ++depth;
            else if (!braces && c == closing && --depth == 0) return;
        }
        fail("Unclosed comment");
    }

    std::optional<Reference> bibtex() {
        expect('@');
        space();
        auto type = name();
        space();
        const char opening = peek();
        if (opening != '{' && opening != '(') fail("Expected '{' or '(' after entry type");
        ++position_;
        const char close = opening == '{' ? '}' : ')';
        if (type == "comment") {
            comment(opening, close);
        } else if (type == "preamble") {
            value(close, false);
            expect(close);
        } else if (type == "string") {
            space();
            auto macro = name();
            space();
            expect('=');
            macros_.insert_or_assign(std::move(macro), value(close, false));
            if (take(',')) space();
            expect(close);
        } else {
            return record(std::move(type), close, false);
        }
        return std::nullopt;
    }

    Reference record(std::string type, char close, bool mepml) {
        space();
        const auto begin = position_;
        while (peek() && peek() != ',' && peek() != close && !whitespace(peek())) ++position_;
        Reference reference{std::string(source_.substr(begin, position_ - begin)),
                            type.empty() ? "misc" : std::move(type), {}};
        space();
        Fields fields;
        while (!take(close)) {
            expect(',');
            space();
            if (take(close)) break;
            const auto field = name();
            space();
            expect('=');
            auto contents = value(close, mepml);
            if (!fields.emplace(field, std::move(contents)).second) fail("Duplicate field " + field);
        }
        for (auto& [field, contents] : fields) {
            if (mepml && field == "type") {
                if (!contents.empty()) reference.type = lower(trim(contents));
            } else {
                reference.set(field, std::move(contents));
            }
        }
        validate(reference);
        return reference;
    }
};

std::string braced(std::string_view value, std::string_view key, std::string_view field) {
    unsigned depth = 0;
    auto error = [&] {
        return std::runtime_error("Unbalanced braces or trailing backslash in "
                                  + std::string(key) + ", field " + std::string(field));
    };
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\') {
            if (++i == value.size()) throw error();
        } else if (value[i] == '{') {
            ++depth;
        } else if (value[i] == '}') {
            if (depth == 0) throw error();
            --depth;
        }
    }
    if (depth != 0) throw error();
    return '{' + std::string(value) + '}';
}

std::string csv_cell(std::string_view value) {
    std::string cell = "\"";
    for (char c : value) {
        if (c == '"') cell += '"';
        cell += c;
    }
    cell += '"';
    return cell;
}

bool selected(std::string_view key, const Reference& reference) {
    return key.empty() || key == reference.key;
}
} // namespace

Format format_from_name(std::string_view name) {
    auto format = lower(name);
    if (format == "bib" || format == "bibtex") return Format::bibtex;
    if (format == "mepml") return Format::mepml;
    if (format == "csv") return Format::csv;
    throw std::runtime_error("Unknown format: " + std::string(name) + ". Use bibtex, mepml or csv.");
}

Format format_from_path(const fs::path& path) {
    auto extension = path_text(path.extension());
    if (extension.empty()) throw std::runtime_error("Specify the bibliography format with --format.");
    return format_from_name(extension.substr(1));
}

std::vector<Reference> parse_import(std::string_view text, Format format) {
    if (format == Format::csv) throw std::runtime_error("Import supports BibTeX and MEPML.");
    auto entries = Parser(text).parse(format == Format::mepml);
    if (entries.empty()) throw std::runtime_error("No citations found.");
    return entries;
}

std::string export_references(const References& references, Format format, std::string_view key) {
    if (!key.empty() && !references.contains(key)) {
        throw std::runtime_error("Unknown citation key: " + std::string(key));
    }
    std::ostringstream output;
    if (format == Format::csv) {
        Fields columns;
        for (const auto& [entry_key, reference] : references) {
            if (!selected(key, reference)) continue;
            for (const auto& [field, value] : reference.fields) columns.try_emplace(field);
        }
        output << "key,type";
        for (const auto& [field, unused] : columns) {
            output << ',' << csv_cell(field == "key" || field == "type" ? "field:" + field : field);
        }
        output << "\r\n";
        for (const auto& [entry_key, reference] : references) {
            if (!selected(key, reference)) continue;
            output << csv_cell(entry_key) << ',' << csv_cell(reference.type);
            for (const auto& [field, unused] : columns) output << ',' << csv_cell(reference.field(field));
            output << "\r\n";
        }
        return output.str();
    }
    for (const auto& [entry_key, reference] : references) {
        if (!selected(key, reference)) continue;
        const bool mepml = format == Format::mepml && !reference.fields.contains("type");
        if (mepml) output << "\\citation(" << entry_key << ",\n  type = {" << reference.type << '}';
        else output << '@' << reference.type << '{' << entry_key;
        for (const auto& [field, value] : reference.fields) {
            output << ",\n  " << field << " = " << braced(value, entry_key, field);
        }
        output << (mepml ? "\n)\n\n" : "\n}\n\n");
    }
    return output.str();
}

void write_export(const Library& library, const fs::path& path, std::string_view contents) {
    auto lock_path = library.path();
    lock_path += ".lock";
    if (same_path(path, library.path()) || same_path(path, lock_path)) {
        throw std::runtime_error("Choose an export path other than the library or its lock file.");
    }
    write_atomic(path, contents);
}

namespace {

// Fills fields the existing reference lacks. Returns whether anything changed.
bool merge_into(Reference& existing, const Reference& incoming) {
    bool changed = false;
    for (const auto& [name, value] : incoming.fields) {
        if (trim(value).empty()) continue;
        const auto current = existing.field(name);
        const bool missing = trim(current).empty();
        // A broken attachment path gives way to one that exists.
        const bool better_file = name == "file" && !attachment_exists(current) && attachment_exists(value);
        if ((missing || better_file) && current != value) {
            existing.set(name, value);
            changed = true;
        }
    }
    return changed;
}

} // namespace

ImportSummary import_references(References& references, std::vector<Reference> imported, ImportMode mode) {
    ImportSummary summary;
    References unique;
    std::vector<std::string> order;
    for (auto& reference : imported) {
        validate(reference);
        if (unique.contains(reference.key)) {
            ++summary.duplicates;
            continue;
        }
        auto key = reference.key;
        order.push_back(key);
        unique.emplace(std::move(key), std::move(reference));
    }
    // Work on a copy so a failure leaves the library untouched.
    auto result = references;
    for (const auto& key : order) {
        auto& reference = unique.at(key);
        const auto found = result.find(key);
        if (found == result.end()) {
            result.emplace(key, std::move(reference));
            ++summary.added;
        } else if (mode == ImportMode::replace) {
            const bool same = found->second.type == reference.type && found->second.fields == reference.fields;
            found->second = std::move(reference);
            ++(same ? summary.unchanged : summary.merged);
        } else if (merge_into(found->second, reference)) {
            ++summary.merged;
        } else {
            ++summary.unchanged;
        }
    }
    references = std::move(result);
    return summary;
}

std::string describe(const ImportSummary& summary) {
    const auto count = [](std::size_t n, const char* one, const char* many) {
        return std::to_string(n) + ' ' + (n == 1 ? one : many);
    };
    std::string text = count(summary.added, "reference added", "references added");
    if (summary.merged) text += ", " + std::to_string(summary.merged) + " updated";
    if (summary.unchanged) text += ", " + std::to_string(summary.unchanged) + " already in the library";
    if (summary.duplicates) text += ", " + count(summary.duplicates, "duplicate key skipped", "duplicate keys skipped");
    return text;
}

void adopt_attachments(std::vector<Reference>& imported, const References& references) {
    for (auto& reference : imported) {
        const auto found = references.find(reference.key);
        if (found == references.end() || attachment_exists(reference.field("file"))) continue;
        const auto file = found->second.field("file");
        if (attachment_exists(file)) reference.set("file", std::string(file));
    }
}

void resolve_attachments(std::vector<Reference>& references, const fs::path& directory) {
    for (auto& reference : references) {
        auto file = reference.field("file");
        if (file.empty() || file.starts_with("~/") || file.find("://") != file.npos) continue;
        auto path = path_from_utf8(file);
        if (path.is_relative()) {
            reference.set("file", path_text(fs::absolute(directory / path).lexically_normal()));
        }
    }
}

} // namespace refpack
