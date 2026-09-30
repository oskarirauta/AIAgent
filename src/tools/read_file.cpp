#include "agent/tools/read_file.hpp"

#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#include "common.hpp"
#include "agent/text_utils.hpp"

namespace agent::tools {

namespace {

// Levenshtein distance for fuzzy filename matching.
static size_t levenshtein(const std::string& a, const std::string& b) {
    size_t m = a.size(), n = b.size();
    if ( m == 0 ) return n;
    if ( n == 0 ) return m;
    std::vector<size_t> prev(n + 1), curr(n + 1);
    for ( size_t j = 0; j <= n; ++j ) prev[j] = j;
    for ( size_t i = 1; i <= m; ++i ) {
        curr[0] = i;
        for ( size_t j = 1; j <= n; ++j ) {
            size_t cost = ( std::tolower(static_cast<unsigned char>(a[i-1])) ==
                            std::tolower(static_cast<unsigned char>(b[j-1])) ) ? 0 : 1;
            curr[j] = std::min({ prev[j] + 1, curr[j-1] + 1, prev[j-1] + cost });
        }
        std::swap(prev, curr);
    }
    return prev[n];
}

// Normalize a filename stem for comparison: lowercase, replace '-' with '_',
// strip common extensions (.cpp/.hpp/.h/.c/.cc/.cxx/.hh/.hxx).
static std::string normalize_stem(const std::string& name) {
    std::string s = name;
    // Strip extension
    static const std::vector<std::string> exts = { ".cpp", ".hpp", ".h", ".c", ".cc", ".cxx", ".hh", ".hxx" };
    for ( const auto& ext : exts ) {
        if ( s.size() > ext.size() &&
             std::equal(ext.rbegin(), ext.rend(), s.rbegin(),
                        [](char a, char b){ return std::tolower(static_cast<unsigned char>(a)) ==
                                                   std::tolower(static_cast<unsigned char>(b)); })) {
            s = s.substr(0, s.size() - ext.size());
            break;
        }
    }
    // Lowercase and normalize separators
    for ( auto& c : s ) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if ( c == '-' ) c = '_';
    }
    return s;
}

// Suggest similar files when a path is not found. Checks the same directory first,
// then optionally searches the project tree. If `search_content` is non-empty,
// also checks whether candidate files contain that string (e.g. a symbol name
// from edit_file's old_string) and prioritizes matches.
static std::string suggest_similar_files(const std::string& missing_path,
                                         const std::string& search_content = "") {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path target(missing_path);
    fs::path parent = target.parent_path();
    if ( parent.empty()) parent = ".";
    std::string target_stem = normalize_stem(target.filename().string());
    if ( target_stem.empty())
        return "";

    struct Candidate {
        std::string path;
        size_t distance;
        bool content_match;
    };
    std::vector<Candidate> candidates;

    // Collect files from the same directory.
    if ( fs::is_directory(parent, ec)) {
        for ( auto it = fs::directory_iterator(parent, ec); it != fs::directory_iterator(); it.increment(ec)) {
            if ( ec || !it->is_regular_file(ec)) continue;
            std::string fname = it->path().filename().string();
            std::string stem = normalize_stem(fname);
            if ( stem.empty()) continue;
            size_t dist = levenshtein(target_stem, stem);
            // Accept if distance <= 3 or <= 40% of the longer stem length.
            size_t max_len = std::max(target_stem.size(), stem.size());
            if ( dist <= 3 || ( max_len > 0 && dist * 100 / max_len <= 40 )) {
                bool cm = false;
                if ( !search_content.empty()) {
                    std::ifstream f(it->path(), std::ios::in);
                    if ( f.is_open()) {
                        std::string line;
                        while ( std::getline(f, line)) {
                            if ( line.find(search_content) != std::string::npos ) {
                                cm = true;
                                break;
                            }
                        }
                    }
                }
                candidates.push_back({ it->path().string(), dist, cm });
            }
        }
    }

    // Sort: content matches first, then by distance.
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) {
                  if ( a.content_match != b.content_match )
                      return a.content_match > b.content_match;
                  return a.distance < b.distance;
              });

    if ( candidates.empty())
        return "";

    std::string hint = "\nDid you mean one of these?";
    size_t shown = 0;
    for ( const auto& c : candidates ) {
        if ( shown >= 5 ) break;
        hint += "\n  - " + c.path;
        if ( c.content_match )
            hint += " (contains '" + search_content + "')";
        else if ( c.distance == 0 )
            hint += " (same name, different extension/separator)";
        ++shown;
    }
    return hint;
}

constexpr size_t DEFAULT_LINES   = 160;     // lines returned when no limit is given
constexpr size_t MAX_LINE_CHARS  = 2000;    // per-line cap (avoids one huge line flooding context)
constexpr size_t MAX_TOTAL_BYTES = 12000;   // overall output cap (keep tool results cheap to replay)
constexpr size_t BINARY_SNIFF_BYTES = 8000; // enough for the binary heuristic without loading the file
constexpr size_t MAX_INPUT_BYTES = 64u * 1024u * 1024u; // explicit safety cap for read_file

// Heuristic binary detection: a NUL byte, or a high share of control bytes.
bool looks_binary(const std::string& data) {
    size_t n = std::min(data.size(), static_cast<size_t>(8000));
    if ( n == 0 )
        return false;
    size_t nonprint = 0;
    for ( size_t i = 0; i < n; ++i ) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if ( c == 0 )
            return true;
        // control chars other than tab/newline/vtab/formfeed/carriage-return
        if ( c < 9 || ( c > 13 && c < 32 ))
            ++nonprint;
    }
    return nonprint * 100 / n > 30;
}

long json_long(const JSON& v, long fallback) {
    if ( v == JSON::TYPE::INT ) return static_cast<long>(static_cast<long long>(v));
    if ( v == JSON::TYPE::FLOAT ) return static_cast<long>(static_cast<long double>(v));
    return fallback;
}

// Read one file and format a line-windowed view (header/footer), bounded by
// max_bytes. Streams line-by-line instead of loading the whole file; shared by
// single and bulk reads.
std::string read_file_section(const std::string& path, long offset, long limit, size_t max_bytes) {
    std::error_code ec;
    auto sz = std::filesystem::file_size(path, ec);
    if ( !ec && sz > MAX_INPUT_BYTES )
        return "error: " + path + " is too large for read_file (" + std::to_string(sz) +
               " bytes; limit " + std::to_string(MAX_INPUT_BYTES) + ")";

    std::ifstream ifd(path, std::ios::in | std::ios::binary);
    if ( !ifd.is_open()) {
        std::string err = std::string("error: cannot open file: ") + path;
        err += suggest_similar_files(path);
        return err;
    }

    std::string prefix(BINARY_SNIFF_BYTES, '\0');
    ifd.read(&prefix[0], static_cast<std::streamsize>(prefix.size()));
    prefix.resize(static_cast<size_t>(ifd.gcount()));
    if ( prefix.empty())
        return "(empty file)";
    if ( looks_binary(prefix))
        return "error: " + path + " appears to be a binary file" +
               ( ec ? std::string() : " (" + std::to_string(sz) + " bytes)" ) + "; not shown.";

    ifd.clear();
    ifd.seekg(0);

    if ( offset < 1 ) offset = 1;
    if ( limit < 1 ) limit = 1;
    const long start = offset - 1;
    const long wanted_end = start + limit;

    std::string out;
    bool byte_capped = false;
    long total = 0;
    long shown_end = start;
    std::string line;
    while ( std::getline(ifd, line)) {
        if ( !line.empty() && line.back() == '\r' )
            line.pop_back();
        ++total;
        long idx = total - 1;
        if ( idx < start || idx >= wanted_end )
            continue;

        std::string ln = agent::normalize_text(std::move(line));
        if ( ln.size() > MAX_LINE_CHARS )
            ln = ln.substr(0, MAX_LINE_CHARS) + " ...[line truncated]";
        if ( out.size() + ln.size() + (out.empty() ? 0 : 1) > max_bytes ) {
            byte_capped = true;
            continue; // keep counting total lines for an accurate footer/header
        }
        if ( !out.empty()) out += "\n";
        out += ln;
        shown_end = idx + 1;
    }

    if ( total == 0 )
        return "(empty file)";
    if ( offset > total )
        return "error: offset " + std::to_string(offset) + " is past the end of the file (" +
               std::to_string(total) + " lines)";

    bool partial = ( start > 0 || shown_end < total );
    std::string header;
    if ( partial )
        header = "[lines " + std::to_string(start + 1) + "-" + std::to_string(shown_end) +
                 " of " + std::to_string(total) + "]\n";

    std::string footer;
    if ( shown_end < total )
        footer = "\n[" + std::to_string(total - shown_end) + " more lines" +
                 (byte_capped ? " (stopped at output cap)" : "") +
                 "; read with offset " + std::to_string(shown_end + 1) + "]";

    return header + out + footer;
}

} // namespace

JSON ReadFile::parameters() const {
    return JSON::Object{
        { "type", "object" },
        { "properties", JSON::Object{
            { "path", JSON::Object{
                { "type", "string" },
                { "description", "absolute or relative path to a single file" }
            }},
            { "paths", JSON::Object{
                { "type", "array" },
                { "items", JSON::Object{ { "type", "string" } } },
                { "description", "read several files at once (their contents are returned together, each under a header); use this instead of many separate calls. offset/limit do not apply in this mode" }
            }},
            { "offset", JSON::Object{
                { "type", "integer" },
                { "description", "1-based line number to start reading from (single-file mode, optional)" }
            }},
            { "limit", JSON::Object{
                { "type", "integer" },
                { "description", "maximum number of lines to read (single-file mode, optional)" }
            }}
        }},
        { "required", JSON::Array{}}
    };
}

std::string ReadFile::execute(const JSON& args) {
    // Bulk mode: read several files in one call, sharing one output budget.
    if ( args.contains("paths") && args["paths"] == JSON::TYPE::ARRAY ) {
        JSON arr = args["paths"];
        std::string out;
        int shown = 0;
        std::vector<std::string> failed_paths;
        for ( size_t i = 0; i < arr.size(); ++i ) {
            std::string p = common::trim_ws(arr[i].to_string());
            if ( p.empty())
                continue;
            size_t remaining = out.size() < MAX_TOTAL_BYTES ? MAX_TOTAL_BYTES - out.size() : 0;
            if ( remaining < 256 ) {
                out += "\n\n[remaining files omitted: output cap reached]";
                break;
            }
            std::string section = read_file_section(p, 1, static_cast<long>(DEFAULT_LINES), remaining);
            if ( !out.empty()) out += "\n\n";
            out += "===== " + p + " =====\n" + section;
            if ( _tracker && section.rfind("error:", 0) != 0 )
                _tracker->note(p);
            else if ( section.rfind("error: cannot open file:", 0) == 0 ) {
                failed_paths.push_back(p);
                if ( _tracker ) _tracker->note_failure(p);
            }
            ++shown;
        }
        if ( shown == 0 )
            return "error: no readable files given in paths";
        if ( !failed_paths.empty()) {
            out += "\n\n[bulk summary: " + std::to_string(shown - static_cast<int>(failed_paths.size())) +
                   "/" + std::to_string(shown) + " files read successfully; " +
                   std::to_string(failed_paths.size()) + " failed]";
        }
        return out;
    }

    // Single-file mode (with optional offset/limit windowing).
    if ( !args.contains("path"))
        return "error: provide `path` (a file) or `paths` (a list of files)";
    std::string path = common::trim_ws(args["path"].to_string());
    bool user_specified_window = args.contains("offset") || args.contains("limit");
    long offset = user_specified_window && args.contains("offset") ? json_long(args["offset"], 1) : 1;
    long limit  = user_specified_window && args.contains("limit")  ? json_long(args["limit"], DEFAULT_LINES)
                                          : static_cast<long>(DEFAULT_LINES);
    std::string out = read_file_section(path, offset, limit, MAX_TOTAL_BYTES);
    if ( _tracker && out.rfind("error:", 0) != 0 )
        _tracker->note(path);
    else if ( _tracker && out.rfind("error: cannot open file:", 0) == 0 )
        _tracker->note_failure(path);
    // Auto-append a compact outline for large files when the model did not
    // request a specific window, so it can navigate without an extra tool call.
    if ( !user_specified_window && out.rfind("error:", 0) != 0 ) {
        namespace fs = std::filesystem;
        std::error_code ec;
        auto fsize = fs::file_size(path, ec);
        // Count lines cheaply to decide whether an outline is useful.
        size_t line_count = 0;
        if ( !ec && fsize > 0 ) {
            std::ifstream cnt(path, std::ios::in | std::ios::binary);
            if ( cnt.is_open()) {
                std::string buf;
                while ( std::getline(cnt, buf)) ++line_count;
            }
        }
        if ( line_count > 500 ) {
            // Reuse outline_file logic by reading definitions from the same path.
            // We inline a lightweight scan here to avoid circular deps.
            std::ifstream src(path, std::ios::in);
            if ( src.is_open()) {
                std::string outline_hdr = "\n\n[file outline (" + std::to_string(line_count) + " lines total):]";
                std::string outline_body;
                size_t defs = 0;
                std::string ln;
                size_t lno = 0;
                while ( std::getline(src, ln)) {
                    ++lno;
                    std::string trimmed = common::trim_ws(ln);
                    if ( trimmed.empty()) continue;
                    // Match common C/C++ definition patterns.
                    bool is_def = false;
                    if ( trimmed.find("class ") == 0 || trimmed.find("struct ") == 0 ||
                         trimmed.find("enum ") == 0 || trimmed.find("namespace ") == 0 )
                        is_def = true;
                    else if ( trimmed.back() == '{' || trimmed.find("(") != std::string::npos ) {
                        // Heuristic: line contains '(' and is not a comment/control statement.
                        if ( trimmed.rfind("//", 0) != 0 && trimmed.rfind("#", 0) != 0 &&
                             trimmed.rfind("if ", 0) != 0 && trimmed.rfind("for ", 0) != 0 &&
                             trimmed.rfind("while ", 0) != 0 && trimmed.rfind("return ", 0) != 0 )
                            is_def = true;
                    }
                    if ( is_def ) {
                        outline_body += "\n  " + std::to_string(lno) + ": " + trimmed;
                        if ( outline_body.size() > 2000 ) { // cap outline size
                            outline_body += "\n  ... (truncated)";
                            break;
                        }
                        ++defs;
                    }
                }
                if ( defs > 0 )
                    out += outline_hdr + outline_body;
            }
        }
    }
    return out;
}

} // namespace agent::tools
