#pragma once

#include "library.hpp"

#include <functional>
#include <vector>

namespace refpack {

// Where downloaded attachments are stored: $REFPACK_ATTACHMENTS, or ~/refpack.
fs::path attachment_directory();

// True for an http(s) URL whose path ends in .pdf.
bool pdf_url(std::string_view url);

// File name used for a reference's downloaded PDF.
std::string pdf_filename(std::string_view key);

// Returns the body of a URL or throws.
using Fetch = std::function<std::string(const std::string& url)>;
std::string http_fetch(const std::string& url);

struct DownloadResult {
    enum class Status { downloaded, reused, kept, failed };
    std::string key;
    std::string url;
    Status status;
    fs::path path;
    std::string error;
};

// Downloads the PDF named by each reference's url field into directory and
// points the reference's file field at it. References that already have an
// existing local file are left alone. Failures are reported, not thrown.
std::vector<DownloadResult> download_pdfs(std::vector<Reference>& references, const fs::path& directory,
                                          const Fetch& fetch = http_fetch,
                                          const std::function<void(const DownloadResult&)>& report = {});

std::string describe(const DownloadResult& result);

} // namespace refpack
