#include "library.hpp"

#include <algorithm>
#include <cstdlib>
#include <cerrno>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace refpack {
namespace {
constexpr std::string_view signature = "refpack 1\n";

class FileLock {
public:
    explicit FileLock(const fs::path& path) {
#ifdef _WIN32
        file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            throw std::system_error(GetLastError(), std::system_category(), "Open lock");
        }
        OVERLAPPED range{};
        if (!LockFileEx(file_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &range)) {
            auto error = GetLastError();
            CloseHandle(file_);
            throw std::system_error(error, std::system_category(), "Lock library");
        }
#else
        file_ = open(path.c_str(), O_CREAT | O_CLOEXEC | O_RDWR, 0600);
        if (file_ == -1) {
            throw std::system_error(errno, std::generic_category(), "Open lock");
        }
        int result;
        do {
            result = flock(file_, LOCK_EX);
        } while (result < 0 && errno == EINTR);
        if (result < 0) {
            auto error = errno;
            close(file_);
            throw std::system_error(error, std::generic_category(), "Lock library");
        }
#endif
    }

    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    ~FileLock() {
#ifdef _WIN32
        CloseHandle(file_);
#else
        close(file_);
#endif
    }

private:
#ifdef _WIN32
    HANDLE file_;
#else
    int file_;
#endif
};

void write_reference(std::ostream& output, const Reference& reference) {
    output << std::quoted(reference.key) << ' ' << std::quoted(reference.type)
           << ' ' << reference.fields.size() << '\n';
    for (const auto& [name, value] : reference.fields) {
        output << std::quoted(name) << ' ' << std::quoted(value) << '\n';
    }
}

bool read_quoted(std::istream& input, std::string& value) {
    input >> std::ws;
    return input.peek() == '"' && static_cast<bool>(input >> std::quoted(value));
}

#ifndef _WIN32
const char* env(const char* name) {
    const char* value = std::getenv(name);
    return value && *value ? value : nullptr;
}
#endif

bool ascii_alnum(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

std::string file_contents(std::istream& input, const fs::path& path) {
    std::ostringstream output;
    char buffer[8192];
    while (input.read(buffer, sizeof buffer) || input.gcount() > 0) {
        output.write(buffer, input.gcount());
    }
    if (input.bad() || !input.eof()) {
        throw std::runtime_error("Cannot read " + path_text(path));
    }
    return output.str();
}

fs::path sibling(const fs::path& path, const char* suffix) {
    auto result = path;
    result += suffix;
    return result;
}
} // namespace

std::string trim(std::string_view text) {
    constexpr std::string_view spaces = " \r\n\t\f\v";
    const auto first = text.find_first_not_of(spaces);
    if (first == text.npos) return {};
    return std::string(text.substr(first, text.find_last_not_of(spaces) - first + 1));
}

std::string lower(std::string_view text) {
    std::string result(text);
    for (char& c : result) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return result;
}

bool valid_name(std::string_view name) {
    return !name.empty() && std::ranges::all_of(name, [](unsigned char c) {
        return ascii_alnum(c) || c == '_' || c == '-';
    });
}

std::string display_text(std::string_view text) {
    std::string result;
    bool pending_space = false;
    auto append = [&](std::string_view part) {
        if (pending_space && !result.empty()) result += ' ';
        pending_space = false;
        result += part;
    };
    for (std::size_t i = 0; i < text.size();) {
        const char c = text[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            pending_space = true;
            ++i;
        } else if (c == '\\') {
            append(text.substr(i, 2));
            i += 2;
        } else if (c == '{' && i + 1 < text.size() && text[i + 1] == '\\') {
            // A group such as {\L} or {\H{o}} is a LaTeX command, so keep it intact.
            const auto begin = i;
            unsigned depth = 0;
            do {
                if (text[i] == '\\') ++i;
                else if (text[i] == '{') ++depth;
                else if (text[i] == '}') --depth;
                ++i;
            } while (i < text.size() && depth != 0);
            i = std::min(i, text.size());
            append(text.substr(begin, i - begin));
        } else if (c == '{' || c == '}') {
            ++i; // Braces that protect capitalisation, such as {GTK}, are not shown.
        } else {
            append(text.substr(i, 1));
            ++i;
        }
    }
    return result;
}

std::string_view Reference::field(std::string_view name) const {
    auto found = fields.find(name);
    if (found != fields.end()) return found->second;
    return {};
}

void Reference::set(std::string name, std::string value) {
    name = lower(trim(name));
    if (!valid_name(name)) {
        throw std::runtime_error("Invalid metadata field: " + name);
    }
    if (value.empty()) fields.erase(name);
    else fields.insert_or_assign(std::move(name), std::move(value));
}

void validate(const Reference& reference) {
    constexpr std::string_view forbidden = ",\\(){}=\"#%";
    if (reference.key.empty() || std::ranges::any_of(reference.key, [&](unsigned char c) {
        return c <= 32 || c == 127 || forbidden.find(static_cast<char>(c)) != forbidden.npos;
    })) {
        throw std::runtime_error("Enter a citation key without whitespace or bibliography punctuation.");
    }
    const auto type = lower(reference.type);
    if (!valid_name(type) || type == "comment" || type == "string" || type == "preamble") {
        throw std::runtime_error("Enter a valid reference type.");
    }
    for (const auto& [name, value] : reference.fields) {
        if (!valid_name(name) || name != lower(name)
            || value.find('\0') != value.npos) {
            throw std::runtime_error("Invalid metadata field: " + name);
        }
    }
}

bool matches(const Reference& reference, std::string_view query) {
    if (query.empty()) return true;
    std::string searchable = reference.key + '\n' + reference.type;
    for (const auto& [name, value] : reference.fields) {
        searchable += '\n' + value;
    }
    searchable = lower(searchable);
    std::istringstream words{lower(query)};
    for (std::string word; words >> word;) {
        if (searchable.find(word) == searchable.npos) return false;
    }
    return true;
}

std::string attachment_key(const fs::path& path, const References& references) {
    std::string base;
    for (unsigned char c : lower(path_text(path.stem()))) {
        if (ascii_alnum(c)) base += static_cast<char>(c);
        else if (!base.empty() && base.back() != '-') base += '-';
    }
    if (!base.empty() && base.back() == '-') base.pop_back();
    if (base.empty()) base = "reference";
    std::string key = base;
    for (unsigned suffix = 2; references.contains(key); ++suffix) {
        key = base + '-' + std::to_string(suffix);
    }
    return key;
}

void insert(References& references, Reference reference) {
    validate(reference);
    if (references.contains(reference.key)) {
        throw std::runtime_error("Citation key already exists: " + reference.key);
    }
    auto key = reference.key;
    references.emplace(std::move(key), std::move(reference));
}

void replace(References& references, std::string_view key, Reference reference) {
    validate(reference);
    const auto found = references.find(key);
    if (found == references.end()) throw std::runtime_error("Unknown citation key: " + std::string(key));
    if (reference.key == key) {
        found->second = std::move(reference);
        return;
    }
    insert(references, std::move(reference));
    references.erase(found);
}

fs::path path_from_utf8(std::string_view text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

std::string path_text(const fs::path& path) {
    auto text = path.u8string();
    return {text.begin(), text.end()};
}

fs::path default_library() {
#ifdef _WIN32
    if (const auto* override_path = _wgetenv(L"REFPACK_LIBRARY"); override_path && *override_path) {
        return override_path;
    }
    if (const auto* appdata = _wgetenv(L"LOCALAPPDATA"); appdata && *appdata) {
        return fs::path(appdata) / "refpack" / "library.refpack";
    }
#else
    if (const char* override_path = env("REFPACK_LIBRARY")) return path_from_utf8(override_path);
#ifdef __APPLE__
    if (const char* home = env("HOME")) {
        return fs::path(home) / "Library" / "Application Support" / "refpack" / "library.refpack";
    }
#else
    if (const char* xdg = env("XDG_DATA_HOME"); xdg && fs::path(xdg).is_absolute()) {
        return fs::path(xdg) / "refpack" / "library.refpack";
    }
    if (const char* home = env("HOME")) {
        return fs::path(home) / ".local" / "share" / "refpack" / "library.refpack";
    }
#endif
#endif
    throw std::runtime_error("Set REFPACK_LIBRARY or pass --library PATH.");
}

std::string read_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open " + path_text(path));
    return file_contents(input, path);
}

void write_atomic(const fs::path& path, std::string_view contents) {
    // Reserve the staging directory on the same filesystem as the destination.
    fs::path staging;
    for (unsigned attempt = 0; attempt < 128; ++attempt) {
        staging = sibling(path, ".tmp");
        staging += std::to_string(attempt);
        if (fs::create_directory(staging)) break;
        staging.clear();
    }
    if (staging.empty()) throw std::runtime_error("Cannot stage " + path_text(path));
    const auto temporary = staging / "data";
    try {
        std::ofstream output(temporary, std::ios::binary);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.close();
        if (!output) throw std::runtime_error("Cannot write " + path_text(path));
#ifdef _WIN32
        if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::system_error(GetLastError(), std::system_category(), "Replace " + path_text(path));
        }
#else
        fs::rename(temporary, path);
#endif
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        fs::remove(staging, ignored);
        throw;
    }
    std::error_code ignored;
    fs::remove(staging, ignored);
}

bool same_path(const fs::path& first, const fs::path& second) {
    std::error_code ignored;
    return fs::weakly_canonical(first) == fs::weakly_canonical(second)
        || fs::equivalent(first, second, ignored);
}

Library::Library(fs::path path) : path_(fs::weakly_canonical(fs::absolute(std::move(path)))) {}

References Library::read() const {
    std::ifstream file(path_, std::ios::binary);
    if (!file) {
        if (!fs::exists(path_)) return {};
        throw std::runtime_error("Cannot open " + path_text(path_));
    }
    const std::string contents = file_contents(file, path_);
    if (!contents.starts_with(signature)) {
        throw std::runtime_error("Unrecognized refpack library: " + path_text(path_));
    }
    std::istringstream input(contents.substr(signature.size()));
    input.imbue(std::locale::classic());
    References references;
    auto corrupt = [&] {
        return std::runtime_error("Malformed refpack library: " + path_text(path_));
    };
    while ((input >> std::ws).peek() != std::char_traits<char>::eof()) {
        Reference reference;
        std::size_t count = 0;
        if (!read_quoted(input, reference.key) || !read_quoted(input, reference.type) || !(input >> count)) {
            throw corrupt();
        }
        for (std::size_t index = 0; index < count; ++index) {
            std::string name, value;
            if (!read_quoted(input, name) || !read_quoted(input, value)
                || !reference.fields.emplace(std::move(name), std::move(value)).second) {
                throw corrupt();
            }
        }
        insert(references, std::move(reference));
    }
    return references;
}

void Library::update(const std::function<void(References&)>& change) const {
    fs::create_directories(path_.parent_path());
    FileLock lock(sibling(path_, ".lock"));
    auto references = read();
    change(references);
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << signature;
    for (const auto& [key, reference] : references) {
        validate(reference);
        if (key != reference.key) throw std::logic_error("Library key mismatch");
        write_reference(output, reference);
    }
    write_atomic(path_, output.str());
}

} // namespace refpack

namespace refpack {

bool attachment_exists(std::string_view file) {
    if (file.empty() || file.find("://") != file.npos) return false;
    std::error_code error;
    return fs::is_regular_file(path_from_utf8(file), error);
}

} // namespace refpack
