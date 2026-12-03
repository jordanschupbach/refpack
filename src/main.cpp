#include "download.hpp"
#include "formats.hpp"

#include <algorithm>
#include <iostream>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#ifdef REFPACK_DESKTOP_LAUNCHER
#include <cerrno>
#include <system_error>
#include <unistd.h>
#endif

namespace {
using namespace refpack;
using Arguments = std::span<const std::string>;

constexpr std::string_view usage = R"(refpack [--library PATH] COMMAND

  gui                                     Open the GTK desktop app if installed
  list [QUERY]                            List or search references
  show KEY                                Show a reference and all fields
  add KEY FIELD=VALUE ...                 Add a reference
  add-file PATH [FIELD=VALUE ...]         Add a file with a suggested key and title
  edit KEY FIELD=VALUE ...                Modify a reference or rename its key
  remove KEY                              Remove a reference
  import FILE [--format FORMAT] [--replace] [--no-download]
                                          Import BibTeX or MEPML and download
                                          linked PDFs to ~/refpack. Existing
                                          references gain missing fields;
                                          --replace overwrites them instead
  export [FILE] [--format FORMAT] [--key KEY]
                                          Export BibTeX, MEPML or CSV
  help                                    Show this help
  --version                               Print the version

Use type=article to set the entry type and field:type to set a metadata
field named type. Use key=NEW to rename a citation, and field= to clear a
metadata value. Quote assignments containing spaces. Import accepts '-'
for stdin with --format. Export defaults to BibTeX on stdout.
)";

[[noreturn]] void error(std::string message) {
    throw std::runtime_error(std::move(message));
}

const Reference& lookup(const References& references, std::string_view key) {
    if (auto found = references.find(key); found != references.end()) return found->second;
    error("Unknown citation key: " + std::string(key));
}

std::string require(Arguments arguments, std::size_t index, std::string_view description) {
    if (index >= arguments.size()) error("Expected " + std::string(description) + ". See refpack help.");
    return arguments[index];
}

void set_fields(Reference& reference, Arguments arguments, bool rename) {
    for (const auto& argument : arguments) {
        const auto equal = argument.find('=');
        if (equal == argument.npos) error("Expected FIELD=VALUE: " + argument);
        auto name = lower(trim(std::string_view(argument).substr(0, equal)));
        auto value = argument.substr(equal + 1);
        if (name == "type") reference.type = lower(trim(value));
        else if (name == "key") {
            if (!rename) error("Pass a citation key as the first argument, or use edit KEY key=NEW.");
            reference.key = trim(value);
        } else {
            if (name.starts_with("field:")) name.erase(0, 6);
            reference.set(std::move(name), std::move(value));
        }
    }
}

void launch(const Library& library) {
#ifdef REFPACK_DESKTOP_LAUNCHER
    const auto path = path_text(library.path());
    std::error_code read_error;
    const auto executable = fs::read_symlink("/proc/self/exe", read_error);
    if (!read_error) {
        const auto adjacent = executable.parent_path() / "refpack-gui";
        execl(adjacent.c_str(), "refpack-gui", "--library", path.c_str(), static_cast<char*>(nullptr));
        if (errno != ENOENT) throw std::system_error(errno, std::generic_category(), "Launch refpack-gui");
    }
    execlp("refpack-gui", "refpack-gui", "--library", path.c_str(), static_cast<char*>(nullptr));
    throw std::system_error(errno, std::generic_category(), "Launch refpack-gui");
#else
    static_cast<void>(library);
    error("The GTK desktop app is unavailable in this build.");
#endif
}

struct TransferOptions {
    std::optional<Format> format;
    std::optional<std::string> file;
    std::string key;
    bool overwrite = false;
    bool download = true;
};

TransferOptions transfer_options(Arguments arguments, bool importing) {
    TransferOptions options;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const auto& argument = arguments[i];
        if (argument == "--format") {
            options.format = format_from_name(require(arguments, ++i, "a format"));
        } else if (argument == "--replace" && importing) {
            options.overwrite = true;
        } else if (argument == "--no-download" && importing) {
            options.download = false;
        } else if (argument == "--key" && !importing) {
            options.key = require(arguments, ++i, "a citation key");
            if (options.key.empty()) error("Expected a citation key after --key.");
        } else if (argument.starts_with("--") || options.file) {
            error("Unexpected argument: " + argument);
        } else {
            options.file = argument;
        }
    }
    if (importing && !options.file) error("Specify a bibliography file or '-' for standard input.");
    return options;
}

void transfer(const Library& library, Arguments arguments, bool importing) {
    const auto options = transfer_options(arguments, importing);
    const bool stdio = !options.file || *options.file == "-";
    const auto path = stdio ? fs::path{} : path_from_utf8(*options.file);
    Format format;
    if (options.format) format = *options.format;
    else if (!stdio) format = format_from_path(path);
    else if (importing) error("Specify --format when importing from standard input.");
    else format = Format::bibtex;

    if (importing) {
        std::string contents;
        if (stdio) {
            std::ostringstream input;
            input << std::cin.rdbuf();
            if (std::cin.bad() || input.bad()) error("Cannot read standard input.");
            contents = input.str();
        } else {
            contents = read_file(path);
        }
        auto imported = parse_import(contents, format);
        if (!stdio) resolve_attachments(imported, path.parent_path());
        const auto mode = options.overwrite ? ImportMode::replace : ImportMode::merge;
        if (options.download && std::ranges::any_of(imported, [](const Reference& reference) {
                return pdf_url(reference.field("url"));
            })) {
            const auto existing = library.read();
            auto check = existing;
            // Validate before spending time on downloads.
            import_references(check, imported, mode);
            if (mode == ImportMode::merge) adopt_attachments(imported, existing);
            download_pdfs(imported, attachment_directory(), http_fetch, [](const DownloadResult& result) {
                std::cout << describe(result) << std::endl;
            });
        }
        ImportSummary summary;
        library.update([&](References& references) {
            summary = import_references(references, std::move(imported), mode);
        });
        std::cout << "Import complete: " << describe(summary) << ".\n";
    } else {
        const auto contents = export_references(library.read(), format, options.key);
        if (stdio) {
            std::cout << contents;
            if (!std::cout) error("Cannot write standard output.");
        } else {
            write_export(library, path, contents);
        }
    }
}

int run(Arguments arguments) {
    std::optional<fs::path> path;
    if (!arguments.empty() && arguments.front() == "--library") {
        auto name = require(arguments, 1, "a library path");
        if (name.empty()) error("Library path is empty.");
        path = path_from_utf8(name);
        arguments = arguments.subspan(2);
    }
#ifdef REFPACK_DESKTOP_LAUNCHER
    constexpr const char* default_command = "gui";
#else
    constexpr const char* default_command = "help";
#endif
    const auto command = arguments.empty() ? std::string(default_command) : arguments.front();
    const auto options = arguments.empty() ? arguments : arguments.subspan(1);
    if (command == "help" || command == "--help" || command == "-h"
        || (options.size() == 1 && options.front() == "--help")) {
        std::cout << usage;
        return 0;
    }
    if (command == "--version") {
        std::cout << "refpack 0.1.0\n";
        return 0;
    }

    const Library library(path ? *path : default_library());
    if (command == "gui") {
        if (!options.empty()) error("Usage: refpack [--library PATH] gui");
        launch(library);
    } else if (command == "list") {
        std::string query;
        for (const auto& word : options) query += ' ' + word;
        for (const auto& [key, reference] : library.read()) {
            if (!matches(reference, query)) continue;
            std::cout << key << '\t' << display_text(reference.field("year")) << '\t'
                      << display_text(reference.field("title")) << '\n';
        }
    } else if (command == "show") {
        if (options.size() != 1) error("Usage: refpack show KEY");
        const auto references = library.read();
        const auto& reference = lookup(references, options.front());
        std::cout << reference.key << " (" << reference.type << ")\n";
        for (const auto& [name, value] : reference.fields) {
            std::cout << name << " = " << value << '\n';
        }
    } else if (command == "add") {
        Reference reference{require(options, 0, "a citation key"), "misc", {}};
        set_fields(reference, options.subspan(1), false);
        const auto key = reference.key;
        library.update([&](References& references) { insert(references, std::move(reference)); });
        std::cout << "Added " << key << '\n';
    } else if (command == "add-file") {
        auto file = fs::canonical(path_from_utf8(require(options, 0, "a file path")));
        if (!fs::is_regular_file(file)) error("Expected a regular file: " + path_text(file));
        Reference reference;
        reference.set("title", path_text(file.stem()));
        reference.set("file", path_text(file));
        std::string key;
        library.update([&](References& references) {
            reference.key = attachment_key(file, references);
            set_fields(reference, options.subspan(1), true);
            key = reference.key;
            insert(references, std::move(reference));
        });
        std::cout << "Added " << key << '\n';
    } else if (command == "edit") {
        if (options.size() < 2) error("Usage: refpack edit KEY FIELD=VALUE ...");
        std::string key;
        library.update([&](References& references) {
            auto reference = lookup(references, options.front());
            set_fields(reference, options.subspan(1), true);
            key = reference.key;
            replace(references, options.front(), std::move(reference));
        });
        std::cout << "Saved " << key << '\n';
    } else if (command == "remove") {
        if (options.size() != 1) error("Usage: refpack remove KEY");
        library.update([&](References& references) {
            if (!references.erase(options.front())) error("Unknown citation key: " + options.front());
        });
        std::cout << "Removed " << options.front() << '\n';
    } else if (command == "import" || command == "export") {
        transfer(library, options, command == "import");
    } else {
        error("Unknown command: " + command + ". See refpack help.");
    }
    return 0;
}
} // namespace

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
#else
int main(int argc, char** argv) {
#endif
    try {
        std::vector<std::string> arguments;
        for (int i = 1; i < argc; ++i) {
#ifdef _WIN32
            arguments.push_back(path_text(fs::path(argv[i])));
#else
            arguments.emplace_back(argv[i]);
#endif
        }
        return run(arguments);
    } catch (const std::exception& exception) {
        std::cerr << "refpack: " << exception.what() << '\n';
        return 1;
    }
}
