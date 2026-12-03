#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace refpack {
namespace fs = std::filesystem;
using Fields = std::map<std::string, std::string, std::less<>>;

struct Reference {
    std::string key;
    std::string type = "misc";
    Fields fields;

    std::string_view field(std::string_view name) const;
    void set(std::string name, std::string value);
};

using References = std::map<std::string, Reference, std::less<>>;

std::string trim(std::string_view text);
std::string lower(std::string_view text);
bool valid_name(std::string_view name);
std::string display_text(std::string_view text);
void validate(const Reference& reference);
bool matches(const Reference& reference, std::string_view query);
std::string attachment_key(const fs::path& path, const References& references);
void insert(References& references, Reference reference);
void replace(References& references, std::string_view key, Reference reference);

fs::path default_library();
fs::path path_from_utf8(std::string_view text);
std::string path_text(const fs::path& path);
std::string read_file(const fs::path& path);
void write_atomic(const fs::path& path, std::string_view contents);
bool same_path(const fs::path& first, const fs::path& second);
// True when a file field names an existing local file.
bool attachment_exists(std::string_view file);

class Library {
public:
    explicit Library(fs::path path);
    const fs::path& path() const { return path_; }
    References read() const;
    void update(const std::function<void(References&)>& change) const;

private:
    fs::path path_;
};

} // namespace refpack
