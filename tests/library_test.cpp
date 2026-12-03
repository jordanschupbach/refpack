#include "download.hpp"
#include "formats.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using namespace refpack;

void check(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

void rejects(const std::function<void()>& operation) {
    try {
        operation();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("Expected operation to fail");
}

struct TestDirectory {
    fs::path path;

    TestDirectory() {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("refpack-test-" + std::to_string(now));
        if (!fs::create_directory(path)) throw std::runtime_error("Cannot create test directory");
    }

    ~TestDirectory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void run() {
    const TestDirectory directory;
    const Library library(directory.path / "library.refpack");
    check(library.read().empty(), "A missing library should open as empty");
    auto mixed = parse_import(R"(
        // Mep citation following a document comment
        \citation(ada42,
          author = Ada Lovelace,
          title = {Notes on {Babbage's} Engine},
          file = {papers/Notes.pdf},
          type = {book})
        @string{journal = "The Computer Journal"}
        @article(knuth84,
          title = "Literate " # {Programming},
          journal = journal,
          month = mar,
          type = {Conference paper},
          year = 1984)
    )", Format::mepml);
    resolve_attachments(mixed, directory.path);
    library.update([&](References& references) {
        import_references(references, std::move(mixed));
    });
    auto references = library.read();
    check(references.size() == 2 && matches(references.at("knuth84"), "LITERAte 1984"), "Search imported data");
    check(references.at("ada42").type == "book", "MEPML entry type");
    check(references.at("ada42").field("file") == path_text(directory.path / "papers" / "Notes.pdf"),
          "Resolve relative attachment");
    const auto& article = references.at("knuth84");
    check(article.field("title") == "Literate Programming" && article.field("journal") == "The Computer Journal"
              && article.field("month") == "March", "BibTeX values and macros");
    check(article.type == "article" && article.field("type") == "Conference paper", "Separate BibTeX metadata type");

    const auto before = read_file(library.path());
    rejects([&] {
        std::vector<Reference> invalid{Reference{"first", "misc", {}}, Reference{"bad key", "misc", {}}};
        library.update([&](References& entries) { import_references(entries, std::move(invalid)); });
    });
    check(before == read_file(library.path()), "Failed import must leave every entry unchanged");

    ImportSummary summary;
    library.update([&](References& entries) {
        summary = import_references(entries, parse_import(R"(
            @article{knuth84, title = {A Different Title}, journal = {The Computer Journal},
                     month = mar, type = {Conference paper}, year = 1984, doi = {10.1093/comjnl/27.2.97}}
            @misc{fresh, note = {first}}
            @misc{fresh, note = {second}}
        )", Format::bibtex));
    });
    references = library.read();
    check(summary.added == 1 && summary.merged == 1 && summary.duplicates == 1, "Summarize a merging import");
    check(references.at("knuth84").field("title") == "Literate Programming"
              && references.at("knuth84").field("doi") == "10.1093/comjnl/27.2.97",
          "Merging keeps existing values and adds missing fields");
    check(references.at("fresh").field("note") == "first", "Repeated keys keep their first occurrence");
    const auto merged = read_file(library.path());
    library.update([&](References& entries) {
        summary = import_references(entries, parse_import("@misc{fresh, note = {first}}", Format::bibtex));
    });
    check(summary.unchanged == 1 && summary.added == 0 && merged == read_file(library.path()),
          "Ignore references already in the library");
    library.update([&](References& entries) {
        summary = import_references(entries, parse_import("@misc{fresh, note = {third}}", Format::bibtex),
                                    ImportMode::replace);
    });
    check(library.read().at("fresh").field("note") == "third", "Replace overwrites matching references");

    write_atomic(directory.path / "real.pdf", "%PDF-1.4");
    auto attached = parse_import("@misc{fresh, file = {real.pdf}}", Format::bibtex);
    resolve_attachments(attached, directory.path);
    library.update([&](References& entries) {
        entries.at("fresh").set("file", path_text(directory.path / "gone.pdf"));
        import_references(entries, attached);
    });
    check(library.read().at("fresh").field("file") == path_text(directory.path / "real.pdf"),
          "An existing attachment replaces a missing one when merging");
    auto reimported = parse_import("@misc{fresh, file = {elsewhere.pdf}}", Format::bibtex);
    adopt_attachments(reimported, library.read());
    check(reimported.front().field("file") == path_text(directory.path / "real.pdf"),
          "Adopt attachments the library already has");

    constexpr std::string_view note = "The \"editor\" said:\nSecond line with \\LaTeX.";
    library.update([&](References& entries) {
        auto reference = entries.at("ada42");
        reference.key = "lovelace";
        reference.set("note", std::string(note));
        replace(entries, "ada42", std::move(reference));
    });
    references = library.read();
    check(!references.contains("ada42") && references.at("lovelace").field("note") == note,
          "Persist rename and multiline metadata");
    for (auto format : {Format::bibtex, Format::mepml}) {
        auto roundtrip = parse_import(export_references(references, format), format);
        check(roundtrip.size() == references.size(), "Export all references");
        for (const auto& reference : roundtrip) {
            const auto& original = references.at(reference.key);
            check(original.type == reference.type && original.fields == reference.fields,
                  "Round-trip nested, multiline and reserved-name metadata");
        }
    }
    auto csv = export_references(references, Format::csv, "lovelace");
    check(csv.find("\"\"editor\"\"") != csv.npos && csv.find("knuth84") == csv.npos,
          "CSV must quote embedded quotes and honor key selection");
    check(parse_import("Exported bibliography\n@book{first} @book{second}", Format::bibtex).size() == 2,
          "BibTeX permits text outside records and multiple records on the same line");
    auto wrapped = parse_import("@article{wrapped,\r\n  title = {On Computable Numbers, with an   \r\n"
                                "           Application},\n  abstract = \"First paragraph\n\n"
                                "    Second paragraph\"}", Format::bibtex);
    check(wrapped.front().field("title") == "On Computable Numbers, with an Application",
          "Join wrapped, indented lines in an imported value");
    check(wrapped.front().field("abstract") == "First paragraph\n\nSecond paragraph",
          "Keep paragraph breaks while removing wrap indentation");
    check(display_text("The {UNIX} \n  Time-Sharing {{S}ystem}") == "The UNIX Time-Sharing System",
          "Display text drops protective braces and collapses whitespace");
    check(display_text(" Erd{\\H{o}}s and {\\L}ukasz, 100\\% ") == "Erd{\\H{o}}s and {\\L}ukasz, 100\\%",
          "Display text keeps LaTeX commands and escapes intact");
    check(display_text("Unbalanced {\\L") == "Unbalanced {\\L" && display_text("trailing \\") == "trailing \\",
          "Display text tolerates malformed input");
    rejects([] { parse_import("@article{paper, title = {Unclosed}", Format::bibtex); });
    rejects([] { parse_import("\\citation(nope, title = {Unclosed}", Format::mepml); });

    check(pdf_url("https://bitcoin.org/bitcoin.pdf") && pdf_url(" HTTP://example.org/A.PDF?download=1 "),
          "Recognize http(s) URLs to PDFs");
    check(!pdf_url("https://arxiv.org/abs/1706.03762") && !pdf_url("file:///tmp/a.pdf")
              && !pdf_url("https://example.org/a.pdf.html") && !pdf_url("https://pdf"),
          "Ignore URLs that are not http(s) PDFs");
    check(pdf_filename("knuth:84/v1") == "knuth_84_v1.pdf" && pdf_filename("..") == "_...pdf",
          "PDF file names are safe");

    const auto downloads = directory.path / "downloads";
    const auto existing = directory.path / "existing.pdf";
    write_atomic(existing, "%PDF-1.4 mine");
    auto linked = parse_import(R"(
        @misc{fetched, url = {https://example.org/paper.pdf}, file = {missing.pdf}}
        @misc{mine, url = {https://example.org/other.pdf}, file = {existing.pdf}}
        @misc{html, url = {https://example.org/error.pdf}}
        @misc{page, url = {https://example.org/index.html}}
    )", Format::bibtex);
    resolve_attachments(linked, directory.path);
    std::vector<std::string> requested;
    const auto fake_fetch = [&](const std::string& url) {
        requested.push_back(url);
        if (url.ends_with("error.pdf")) return std::string("<html>Not found</html>");
        return std::string("%PDF-1.7 downloaded");
    };
    auto results = download_pdfs(linked, downloads, fake_fetch);
    check(results.size() == 3 && requested.size() == 2, "Download only missing PDF links");
    check(results[0].status == DownloadResult::Status::downloaded
              && linked[0].field("file") == path_text(downloads / "fetched.pdf")
              && read_file(downloads / "fetched.pdf") == "%PDF-1.7 downloaded",
          "Store downloaded PDFs and attach them");
    check(results[1].status == DownloadResult::Status::kept && linked[1].field("file") == path_text(existing),
          "Keep existing local attachments");
    check(results[2].status == DownloadResult::Status::failed && linked[2].field("file").empty()
              && !fs::exists(downloads / "html.pdf"),
          "Reject responses that are not PDFs");
    check(linked[3].field("file").empty(), "Ignore non-PDF URLs");
    requested.clear();
    linked[0].set("file", "");
    results = download_pdfs(linked, downloads, fake_fetch);
    check(results[0].status == DownloadResult::Status::reused && requested.size() == 1,
          "Reuse previously downloaded PDFs");
}
} // namespace

int main() {
    try {
        run();
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}
