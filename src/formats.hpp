#pragma once

#include "library.hpp"

#include <vector>

namespace refpack {

enum class Format { bibtex, mepml, csv };

Format format_from_name(std::string_view name);
Format format_from_path(const fs::path& path);
std::vector<Reference> parse_import(std::string_view text, Format format);
std::string export_references(const References& references, Format format, std::string_view key = {});
void write_export(const Library& library, const fs::path& path, std::string_view contents);

enum class ImportMode { merge, replace };

struct ImportSummary {
    std::size_t added = 0;
    std::size_t merged = 0;     // existing references that gained fields
    std::size_t unchanged = 0;  // already in the library, ignored
    std::size_t duplicates = 0; // repeated keys within the import, ignored
};

// Adds new references. With merge, an existing reference keeps its values
// and only gains fields it lacks; with replace, it is overwritten. Repeated
// keys within the import keep their first occurrence.
ImportSummary import_references(References& references, std::vector<Reference> imported,
                                ImportMode mode = ImportMode::merge);
std::string describe(const ImportSummary& summary);
// Points imported references at attachments their library copies already have.
void adopt_attachments(std::vector<Reference>& imported, const References& references);
void resolve_attachments(std::vector<Reference>& references, const fs::path& directory);

} // namespace refpack
