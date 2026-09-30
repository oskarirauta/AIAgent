#include "agent/tools/edit_file.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <cctype>
#include <vector>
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
    for ( auto& c : s ) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if ( c == '-' ) c = '_';
    }
    return s;
}

// Suggest similar files when a path is not found. If `search_content` is non-empty,
// checks whether candidate files contain that string and prioritizes matches.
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

    if ( fs::is_directory(parent, ec)) {
        for ( auto it = fs::directory_iterator(parent, ec); it != fs::directory_iterator(); it.increment(ec)) {
            if ( ec || !it->is_regular_file(ec)) continue;
            std::string fname = it->path().filename().string();
            std::string stem = normalize_stem(fname);
            if ( stem.empty()) continue;
            size_t dist = levenshtein(target_stem, stem);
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
            hint += " (contains the text you wanted to edit)";
        else if ( c.distance == 0 )
            hint += " (same name, different extension/separator)";
        ++shown;
    }
    return hint;
}

bool json_truthy(const JSON& v) {
    if ( v == JSON::TYPE::STRING ) {
        std::string s = common::to_lower(v.to_string());
        return s == "true" || s == "1" || s == "yes";
    }
    return v.to_bool();
}

struct EditResult {
    bool ok = false;
    std::string error;   // reason when !ok (a substring like "not found"/"identical"/"appears N times")
    std::string content; // updated content when ok
    size_t replacements = 0;
    size_t hit = 0;      // byte offset of the first replacement within `content`
    size_t hit_len = 0;  // length of the inserted new_string
};

// A numbered snippet of `content` around [from, from+len): the touched lines
// plus `ctx` lines of context each side — lets the model verify the splice
// landed correctly without re-reading the file.
std::string region_snippet(const std::string& content, size_t from, size_t len, size_t ctx = 3) {
    std::vector<size_t> starts;                      // byte offset of each line start
    starts.push_back(0);
    for ( size_t i = 0; i < content.size(); ++i )
        if ( content[i] == '\n' && i + 1 < content.size())
            starts.push_back(i + 1);

    auto line_of = [&](size_t off) {
        size_t lo = 0, hi = starts.size();
        while ( lo + 1 < hi ) {
            size_t mid = ( lo + hi ) / 2;
            if ( starts[mid] <= off ) lo = mid; else hi = mid;
        }
        return lo;                                    // 0-based line index
    };

    size_t first = line_of(from);
    size_t last = line_of(from + ( len ? len - 1 : 0 ));
    size_t begin = first > ctx ? first - ctx : 0;
    size_t end = std::min(starts.size() - 1, last + ctx);

    const size_t max_lines = 24;                      // keep the result compact
    std::string out = "[verify: lines " + std::to_string(begin + 1) + "-" +
                      std::to_string(end + 1) + "]\n";
    size_t shown = 0;
    for ( size_t l = begin; l <= end; ++l ) {
        if ( shown++ >= max_lines ) { out += "…\n"; break; }
        size_t s = starts[l];
        size_t e = content.find('\n', s);
        if ( e == std::string::npos ) e = content.size();
        std::string ln = content.substr(s, e - s);
        if ( ln.size() > 200 ) ln = ln.substr(0, 200) + "…";
        out += std::to_string(l + 1) + ": " + ln + "\n";
    }
    return out;
}

// Collapse every whitespace run to a single space and trim the edges, so an
// indentation/blank-line mismatch still compares equal.
std::string squash_ws(const std::string& s) {
    std::string out;
    bool in_ws = true; // leading whitespace dropped
    for ( unsigned char c : s ) {
        if ( std::isspace(c)) {
            if ( !in_ws ) out += ' ';
            in_ws = true;
        } else {
            out += static_cast<char>(c);
            in_ws = false;
        }
    }
    while ( !out.empty() && out.back() == ' ' )
        out.pop_back();
    return out;
}

// When old_string is not found verbatim, find the closest on-disk region so the
// model can correct its match WITHOUT re-reading the whole file. Strategy:
// compare whitespace-squashed line windows of the same line count as the needle
// and pick the window sharing the most squashed lines (first line weighted).
// Returns "" when nothing is even close.
std::string near_miss_hint(const std::string& content, const std::string& old_s) {
    auto split = [](const std::string& s) {
        std::vector<std::string> v;
        std::istringstream is(s);
        std::string l;
        while ( std::getline(is, l))
            v.push_back(l);
        if ( v.empty())
            v.push_back("");
        return v;
    };
    std::vector<std::string> file = split(content);
    std::vector<std::string> want = split(old_s);
    if ( file.size() < want.size())
        return "";

    std::vector<std::string> want_sq;
    want_sq.reserve(want.size());
    for ( const auto& l : want )
        want_sq.push_back(squash_ws(l));

    size_t best_score = 0, best_at = 0;
    for ( size_t at = 0; at + want.size() <= file.size(); ++at ) {
        size_t score = 0;
        for ( size_t k = 0; k < want.size(); ++k ) {
            if ( squash_ws(file[at + k]) == want_sq[k] )
                score += ( k == 0 ) ? 2 : 1; // anchor on the first line
        }
        if ( score > best_score ) {
            best_score = score;
            best_at = at;
        }
    }
    // Require a meaningful match: at least half the needle's lines (weighted).
    if ( best_score * 2 < want.size() + 1 )
        return "";

    size_t from = best_at;                       // 0-based
    size_t to = best_at + want.size();           // exclusive
    std::string hint = "closest on-disk region is lines " + std::to_string(from + 1) +
                       "-" + std::to_string(to) + " (differs in whitespace or small edits):\n";
    const size_t max_lines = 40;
    for ( size_t i = from; i < to && i - from < max_lines; ++i )
        hint += file[i] + "\n";
    if ( to - from > max_lines )
        hint += "…\n";
    return hint;
}

struct WindowHit {
    size_t start = 0;
    size_t len = 0;
};

std::vector<WindowHit> whitespace_line_hits(const std::string& content, const std::string& old_s) {
    // Conservative auto-recovery for the common failure mode: the model copied a
    // multi-line snippet with different indentation/blank-line whitespace. Only
    // line-oriented multi-line snippets are accepted; single-line fuzzy edits are
    // too easy to apply to the wrong substring.
    if ( old_s.find('\n') == std::string::npos )
        return {};

    std::vector<std::string> want_lines;
    {
        std::istringstream is(old_s);
        std::string l;
        while ( std::getline(is, l))
            want_lines.push_back(l);
    }
    if ( want_lines.size() < 2 )
        return {};

    std::vector<size_t> starts;
    starts.push_back(0);
    for ( size_t i = 0; i < content.size(); ++i )
        if ( content[i] == '\n' && i + 1 < content.size())
            starts.push_back(i + 1);
    if ( starts.size() < want_lines.size())
        return {};

    auto line_end = [&](size_t line) {
        size_t e = content.find('\n', starts[line]);
        return e == std::string::npos ? content.size() : e;
    };

    std::string want_sq = squash_ws(old_s);
    bool wants_trailing_nl = !old_s.empty() && old_s.back() == '\n';
    std::vector<WindowHit> hits;
    size_t n = want_lines.size();
    for ( size_t at = 0; at + n <= starts.size(); ++at ) {
        size_t s = starts[at];
        size_t e = line_end(at + n - 1);
        if ( wants_trailing_nl && e < content.size() && content[e] == '\n' )
            ++e;
        std::string cand = content.substr(s, e - s);
        if ( squash_ws(cand) == want_sq )
            hits.push_back({ s, e - s });
    }
    return hits;
}

// Apply one old->new replacement to `content` (sequential — later edits see the
// result of earlier ones). Enforces a unique match unless replace_all.
EditResult apply_one(const std::string& content, const std::string& old_s,
                     const std::string& new_s, bool replace_all) {
    if ( old_s.empty())
        return { false, "old_string must be non-empty (use write_file to create a file)", {}, 0 };
    if ( old_s == new_s )
        return { false, "old_string and new_string are identical", {}, 0 };

    size_t count = 0, scan = 0;
    while (( scan = content.find(old_s, scan)) != std::string::npos ) { ++count; scan += old_s.size(); }
    if ( count == 0 ) {
        // read_file shows the model a NORMALISED view (smart quotes/em-dashes/BOM ->
        // ASCII), so an old_string built from it won't match the raw bytes. Match
        // against the normalised content and edit the corresponding RAW span.
        std::vector<size_t> nmap;
        std::string norm = agent::normalize_text_mapped(content, nmap);
        std::string norm_old = agent::normalize_text(old_s);
        std::vector<size_t> hits;
        for ( size_t ns = 0; !norm_old.empty() && ( ns = norm.find(norm_old, ns)) != std::string::npos; ns += norm_old.size())
            hits.push_back(ns);
        if ( hits.size() > 1 && !replace_all )
            return { false, "old_string appears " + std::to_string(hits.size()) +
                            " times; add surrounding context to make it unique, or set replace_all=true", {}, 0 };
        if ( !hits.empty()) {
            std::string result;
            size_t rawpos = 0, first_hit = std::string::npos, reps = 0;
            for ( size_t h : hits ) {
                size_t rs = nmap[h], re = nmap[h + norm_old.size()];
                result += content.substr(rawpos, rs - rawpos);
                if ( first_hit == std::string::npos ) first_hit = result.size();
                result += new_s;
                rawpos = re;
                ++reps;
                if ( !replace_all ) break;
            }
            result += content.substr(rawpos);
            return { true, "", result, reps, first_hit == std::string::npos ? 0 : first_hit, new_s.size() };
        }

        auto ws_hits = whitespace_line_hits(content, old_s);
        if ( ws_hits.size() > 1 && !replace_all )
            return { false, "old_string whitespace-normalized match appears " + std::to_string(ws_hits.size()) +
                            " times; add surrounding context to make it unique, or set replace_all=true", {}, 0 };
        if ( !ws_hits.empty()) {
            std::string result;
            size_t rawpos = 0, first_hit = std::string::npos, reps = 0;
            for ( const auto& h : ws_hits ) {
                result += content.substr(rawpos, h.start - rawpos);
                if ( first_hit == std::string::npos ) first_hit = result.size();
                result += new_s;
                rawpos = h.start + h.len;
                ++reps;
                if ( !replace_all ) break;
            }
            result += content.substr(rawpos);
            return { true, "", result, reps, first_hit == std::string::npos ? 0 : first_hit, new_s.size() };
        }

        std::string err = "old_string not found (it must match exactly, including whitespace)";
        std::string hint = near_miss_hint(content, old_s);
        if ( !hint.empty())
            err += "; " + hint + "correct old_string against the text above — no need to re-read the file";
        return { false, err, {}, 0 };
    }
    if ( count > 1 && !replace_all )
        return { false, "old_string appears " + std::to_string(count) +
                        " times; add surrounding context to make it unique, or set replace_all=true", {}, 0 };

    std::string result;
    size_t replacements = 0;
    size_t first_hit = std::string::npos;
    if ( replace_all ) {
        size_t pos = 0;
        while ( pos < content.size()) {
            size_t hit = content.find(old_s, pos);
            if ( hit == std::string::npos ) { result += content.substr(pos); break; }
            if ( first_hit == std::string::npos )
                first_hit = result.size() + ( hit - pos );
            result += content.substr(pos, hit - pos) + new_s;
            pos = hit + old_s.size();
            ++replacements;
        }
    } else {
        size_t hit = content.find(old_s);
        result = content.substr(0, hit) + new_s + content.substr(hit + old_s.size());
        replacements = 1;
        first_hit = hit;
    }
    return { true, "", result, replacements,
             first_hit == std::string::npos ? 0 : first_hit, new_s.size() };
}

} // namespace

JSON EditFile::parameters() const {
    return JSON::Object{
        { "type", "object" },
        { "properties", JSON::Object{
            { "path", JSON::Object{
                { "type", "string" },
                { "description", "absolute or relative path to the file to edit" }
            }},
            { "old_string", JSON::Object{
                { "type", "string" },
                { "description", "the exact text to replace (unique unless replace_all)" }
            }},
            { "new_string", JSON::Object{
                { "type", "string" },
                { "description", "the replacement text" }
            }},
            { "replace_all", JSON::Object{
                { "type", "boolean" },
                { "description", "replace every occurrence instead of requiring a unique match (optional)" }
            }},
            { "edits", JSON::Object{
                { "type", "array" },
                { "items", JSON::Object{
                    { "type", "object" },
                    { "properties", JSON::Object{
                        { "old_string", JSON::Object{ { "type", "string" } } },
                        { "new_string", JSON::Object{ { "type", "string" } } },
                        { "replace_all", JSON::Object{ { "type", "boolean" } } }
                    }},
                    { "required", JSON::Array{ "old_string", "new_string" } }
                }},
                { "description", "apply several edits to the file in one atomic call (instead of "
                                 "old_string/new_string). Edits apply in order — a later edit sees the "
                                 "result of earlier ones. If any edit fails, the file is left unchanged." }
            }}
        }},
        { "required", JSON::Array{ "path" }}
    };
}

std::string EditFile::execute(const JSON& args) {
    // A missing or null `path` must give a clear error. Without this guard
    // args["path"].to_string() on a JSON null yields the string "null", which is
    // non-empty, so it slips past the empty-check and surfaces as the misleading
    // "file does not exist: null (use write_file to create it)".
    if ( args != JSON::TYPE::OBJECT || !args.contains("path") || args["path"] != JSON::TYPE::STRING )
        return "error: provide a `path` string (the file to edit)";
    std::string path = common::trim_ws(args["path"].to_string());
    if ( path.empty())
        return "error: provide a file `path`";

    std::error_code ec;
    if ( !std::filesystem::is_regular_file(path, ec)) {
        // Extract a short search key from old_string to prioritize candidates
        // that contain the text the model wanted to edit.
        std::string search_key;
        if ( args.contains("old_string") && args["old_string"] == JSON::TYPE::STRING ) {
            search_key = args["old_string"].to_string();
            // Use first non-empty line as search key (avoids huge reads).
            auto nl = search_key.find('\n');
            if ( nl != std::string::npos )
                search_key = search_key.substr(0, nl);
            if ( search_key.size() > 80 )
                search_key = search_key.substr(0, 80);
        } else if ( args.contains("edits") && args["edits"] == JSON::TYPE::ARRAY &&
                    args["edits"].size() > 0 ) {
            JSON e0 = args["edits"][0];
            if ( e0.contains("old_string") && e0["old_string"] == JSON::TYPE::STRING ) {
                search_key = e0["old_string"].to_string();
                auto nl = search_key.find('\n');
                if ( nl != std::string::npos )
                    search_key = search_key.substr(0, nl);
                if ( search_key.size() > 80 )
                    search_key = search_key.substr(0, 80);
            }
        }
        std::string err = "error: file does not exist: " + path + " (use write_file to create it)";
        err += suggest_similar_files(path, search_key);
        if ( _tracker ) _tracker->note_failure(path);
        return err;
    }

    // Lost-update guard: if the file changed on disk since the model read it, the
    // old_string may match a stale region — refuse and ask for a fresh read.
    if ( _tracker ) {
        std::string stale = _tracker->stale_reason(path);
        if ( !stale.empty())
            return "error: " + stale;
    }

    std::string content;
    {
        std::ifstream ifd(path, std::ios::in | std::ios::binary);
        if ( !ifd.is_open()) {
            if ( _tracker ) _tracker->note_failure(path);
            return "error: cannot read file: " + path;
        }
        std::stringstream ss; ss << ifd.rdbuf();
        content = ss.str();
    }

    std::string result = content;
    size_t total_replacements = 0;
    size_t edit_count = 0;
    std::string verify; // numbered snippets of the touched regions

    if ( args.contains("edits") && args["edits"] == JSON::TYPE::ARRAY ) {
        // Multi-edit: apply each edit in order to an in-memory copy; only write if
        // every edit succeeds (atomic — a failure leaves the file untouched).
        JSON edits = args["edits"];
        if ( edits.size() == 0 )
            return "error: `edits` is empty";
        for ( size_t i = 0; i < edits.size(); ++i ) {
            JSON e = edits[i];
            std::string old_s = e.contains("old_string") ? e["old_string"].to_string() : "";
            std::string new_s = e.contains("new_string") ? e["new_string"].to_string() : "";
            bool ra = e.contains("replace_all") && json_truthy(e["replace_all"]);
            EditResult r = apply_one(result, old_s, new_s, ra);
            if ( !r.ok )
                return "error: edit #" + std::to_string(i + 1) + ": " + r.error +
                       " (in " + path + "; file left unchanged)";
            result = r.content;
            total_replacements += r.replacements;
            ++edit_count;
            if ( verify.size() < 4096 )
                verify += region_snippet(result, r.hit, r.hit_len);
        }
    } else {
        // Single edit (old_string / new_string).
        std::string old_s = args.contains("old_string") ? args["old_string"].to_string() : "";
        std::string new_s = args.contains("new_string") ? args["new_string"].to_string() : "";
        bool ra = args.contains("replace_all") && json_truthy(args["replace_all"]);
        EditResult r = apply_one(result, old_s, new_s, ra);
        if ( !r.ok )
            return "error: " + r.error + " (in " + path + ")";
        result = r.content;
        total_replacements = r.replacements;
        edit_count = 1;
        verify = region_snippet(result, r.hit, r.hit_len);
    }

    // Atomic commit: temp file in the same directory, then rename over the target,
    // so the "atomic — file left unchanged on failure" guarantee holds on disk too.
    std::error_code wec;
    std::filesystem::path tmp(path);
    tmp += ".aiagent-tmp";
    {
        std::ofstream ofd(tmp, std::ios::out | std::ios::trunc | std::ios::binary);
        if ( !ofd.is_open())
            return "error: cannot open file for writing: " + path;
        ofd << result;
        ofd.close();
        if ( !ofd.good()) {
            std::filesystem::remove(tmp, wec);
            return "error: failed to write file: " + path;
        }
    }
    std::filesystem::rename(tmp, std::filesystem::path(path), wec);
    if ( wec ) {
        std::error_code ig;
        std::filesystem::remove(tmp, ig);
        return "error: failed to commit file: " + path + " (" + wec.message() + ")";
    }

    if ( _tracker )
        _tracker->note_content(path, result); // stamp exactly what this session wrote

    std::string summary = edit_count > 1
        ? "ok: edited " + path + " (" + std::to_string(edit_count) + " edits, " +
          std::to_string(total_replacements) + " replacements)"
        : "ok: edited " + path + " (" + std::to_string(total_replacements) +
          ( total_replacements == 1 ? " replacement)" : " replacements)" );
    // The touched region(s) with context, so the model can verify the splice
    // without a follow-up read_file.
    if ( !verify.empty())
        summary += "\n" + verify;
    return summary;
}

} // namespace agent::tools
