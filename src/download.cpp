#include "download.hpp"

#include <curl/curl.h>

#include <cstdlib>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace refpack {
namespace {

constexpr std::size_t max_download = 512u * 1024 * 1024;

bool is_pdf(std::string_view data) {
    // The header may follow a few bytes of junk, which readers tolerate.
    return data.substr(0, 1024).find("%PDF-") != std::string_view::npos;
}

struct Sink {
    std::string body;
    bool too_large = false;
};

std::size_t append(char* data, std::size_t size, std::size_t count, void* target) {
    auto& sink = *static_cast<Sink*>(target);
    const auto bytes = size * count;
    if (sink.body.size() + bytes > max_download) {
        sink.too_large = true;
        return 0;
    }
    sink.body.append(data, bytes);
    return bytes;
}

} // namespace

fs::path attachment_directory() {
#ifdef _WIN32
    if (const auto* custom = _wgetenv(L"REFPACK_ATTACHMENTS"); custom && *custom) return custom;
    if (const auto* home = _wgetenv(L"USERPROFILE"); home && *home) return fs::path(home) / "refpack";
#else
    if (const char* custom = std::getenv("REFPACK_ATTACHMENTS"); custom && *custom) return path_from_utf8(custom);
    if (const char* home = std::getenv("HOME"); home && *home) return path_from_utf8(home) / "refpack";
#endif
    throw std::runtime_error("Set HOME or REFPACK_ATTACHMENTS to download attachments.");
}

bool pdf_url(std::string_view url) {
    const auto text = lower(trim(url));
    if (!text.starts_with("http://") && !text.starts_with("https://")) return false;
    const auto path = std::string_view(text).substr(0, text.find_first_of("?#"));
    return path.ends_with(".pdf") && path.find('/', path.find("://") + 3) != path.npos;
}

std::string pdf_filename(std::string_view key) {
    std::string name;
    for (unsigned char c : key) {
        const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                       || c == '-' || c == '_' || c == '.' || c >= 0x80;
        name += safe ? static_cast<char>(c) : '_';
    }
    if (name.empty() || name.front() == '.') name.insert(0, "_");
    return name + ".pdf";
}

std::string http_fetch(const std::string& url) {
    static std::once_flag initialized;
    std::call_once(initialized, [] {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) throw std::runtime_error("Cannot initialize libcurl");
    });
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) throw std::runtime_error("Cannot initialize libcurl");
    Sink sink;
    char message[CURL_ERROR_SIZE] = {};
    auto* handle = curl.get();
    curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, message);
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(handle, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(handle, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 20L);
    // Abort transfers that stall below 1 KB/s for a minute.
    curl_easy_setopt(handle, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(handle, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(handle, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(handle, CURLOPT_USERAGENT, "refpack/0.1.0");
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, append);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &sink);
    if (const auto code = curl_easy_perform(handle); code != CURLE_OK) {
        if (sink.too_large) throw std::runtime_error("File is larger than 512 MB");
        throw std::runtime_error(*message ? message : curl_easy_strerror(code));
    }
    return std::move(sink.body);
}

std::vector<DownloadResult> download_pdfs(std::vector<Reference>& references, const fs::path& directory,
                                          const Fetch& fetch,
                                          const std::function<void(const DownloadResult&)>& report) {
    std::vector<DownloadResult> results;
    for (auto& reference : references) {
        const auto url = trim(reference.field("url"));
        if (!pdf_url(url)) continue;
        DownloadResult result{reference.key, url, DownloadResult::Status::failed, {}, {}};
        try {
            if (attachment_exists(reference.field("file"))) {
                result.status = DownloadResult::Status::kept;
                result.path = path_from_utf8(reference.field("file"));
            } else {
                result.path = directory / path_from_utf8(pdf_filename(reference.key));
                std::error_code missing;
                if (fs::is_regular_file(result.path, missing) && is_pdf(read_file(result.path))) {
                    result.status = DownloadResult::Status::reused;
                } else {
                    const auto data = fetch(url);
                    if (!is_pdf(data)) throw std::runtime_error("The server did not return a PDF");
                    fs::create_directories(directory);
                    write_atomic(result.path, data);
                    result.status = DownloadResult::Status::downloaded;
                }
                reference.set("file", path_text(result.path));
            }
        } catch (const std::exception& error) {
            result.status = DownloadResult::Status::failed;
            result.error = error.what();
        }
        if (report) report(result);
        results.push_back(std::move(result));
    }
    return results;
}

std::string describe(const DownloadResult& result) {
    switch (result.status) {
    case DownloadResult::Status::downloaded: return result.key + ": downloaded " + path_text(result.path);
    case DownloadResult::Status::reused: return result.key + ": using existing " + path_text(result.path);
    case DownloadResult::Status::kept: return result.key + ": kept attachment " + path_text(result.path);
    case DownloadResult::Status::failed: break;
    }
    return result.key + ": could not download " + result.url + " (" + result.error + ")";
}

} // namespace refpack
