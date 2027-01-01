// SPDX-License-Identifier: Apache-2.0
#include "gamut/editor/code_editor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>

namespace gamut::editor {

namespace {
constexpr std::array<std::string_view, 13> kSourceExtensions{
    ".luau", ".lua", ".vgraph", ".vbt", ".vanim", ".vshader", ".vmat", ".vscene", ".vprefab", ".vstyle", ".json", ".cpp", ".hpp"};

bool is_path_char(char c) {
    const auto u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '/' || c == '\\' || c == '.' || c == '_' || c == '-' || u >= 0x80 ||
           c == ':'; // drive letters; the line separator is checked separately
}

int read_number(std::string_view s, std::size_t& i) {
    int v = 0, digits = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && digits < 9) {
        v = v * 10 + (s[i] - '0');
        ++i;
        ++digits;
    }
    return digits ? v : -1;
}

void replace_all(std::string& s, std::string_view from, const std::string& to) {
    for (std::size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size())) s.replace(p, from.size(), to);
}
} // namespace

bool parse_source_location(std::string_view text, SourceLocation& out) {
    std::size_t best = std::string_view::npos;
    SourceLocation found;
    for (std::string_view ext : kSourceExtensions) {
        for (std::size_t p = text.find(ext); p != std::string_view::npos; p = text.find(ext, p + 1)) {
            const std::size_t end = p + ext.size();
            if (end >= text.size() || text[end] != ':') continue;
            std::size_t i = end + 1;
            const int line = read_number(text, i);
            if (line <= 0) continue;
            int column = 0;
            if (i + 1 < text.size() && text[i] == ':' && std::isdigit(static_cast<unsigned char>(text[i + 1]))) {
                ++i;
                column = std::max(0, read_number(text, i));
            }
            std::size_t start = p;
            while (start > 0 && is_path_char(text[start - 1])) --start;
            // A leading "error:" or "[string" is not part of the path: keep what follows the last ':'
            // that is not a Windows drive letter ("C:\...").
            std::string_view path = text.substr(start, end - start);
            for (std::size_t c = path.find(':'); c != std::string_view::npos; c = path.find(':')) {
                const bool drive = c == 1 && std::isalpha(static_cast<unsigned char>(path[0])) && path.size() > 2 &&
                                   (path[2] == '\\' || path[2] == '/');
                if (drive) break;
                path.remove_prefix(c + 1);
            }
            if (path.size() <= ext.size()) continue;
            if (p < best) {
                best = p;
                found = {std::string(path), line, column};
            }
            break;
        }
    }
    if (best == std::string_view::npos) return false;
    out = std::move(found);
    return true;
}

Result<std::vector<std::string>> split_command_line(std::string_view command) {
    std::vector<std::string> words;
    std::string cur;
    bool in_word = false, quoted = false;
    for (std::size_t i = 0; i < command.size(); ++i) {
        const char c = command[i];
        if (quoted) {
            if (c == '\\' && i + 1 < command.size() && command[i + 1] == '"') {
                cur += '"';
                ++i;
            } else if (c == '"') {
                quoted = false;
            } else {
                cur += c;
            }
        } else if (c == '"') {
            quoted = in_word = true;
        } else if (c == ' ' || c == '\t') {
            if (in_word) words.push_back(std::move(cur));
            cur.clear();
            in_word = false;
        } else {
            cur += c;
            in_word = true;
        }
    }
    if (quoted) return make_error(ErrorCode::InvalidArgument, "unterminated quote in the code editor command");
    if (in_word) words.push_back(std::move(cur));
    return words;
}

Result<std::vector<std::string>> code_editor_argv(std::string_view command, const std::string& project_dir,
                                                  const std::string& file, int line, int column,
                                                  const std::function<bool(std::string_view)>& find) {
    const int ln = std::max(1, line), col = std::max(1, column);
    std::vector<std::string> words;
    if (command.find_first_not_of(" \t") == std::string_view::npos) {
        struct Known {
            const char* program;
            const char* args;
        };
        static constexpr std::array<Known, 4> kKnown{{{"code", "{project} -g {file}:{line}:{column}"},
                                                      {"codium", "{project} -g {file}:{line}:{column}"},
                                                      {"zed", "{project} {file}:{line}:{column}"},
                                                      {"subl", "{project} {file}:{line}:{column}"}}};
        for (const Known& k : kKnown)
            if (find && find(k.program)) {
                words.emplace_back(k.program);
                auto rest = split_command_line(k.args);
                for (auto& w : *rest) words.push_back(std::move(w));
                break;
            }
        if (words.empty()) return words; // caller falls back to the system handler
    } else {
        auto split = split_command_line(command);
        if (!split) return std::move(split).error();
        words = std::move(*split);
        if (words.empty()) return words;
        // A template without {file} gets the file appended, so "kate" or "notepad++" just work.
        bool has_file = false;
        for (const auto& w : words) has_file = has_file || w.find("{file}") != std::string::npos;
        if (!has_file) words.emplace_back("{file}");
    }
    for (auto& w : words) {
        replace_all(w, "{project}", project_dir);
        replace_all(w, "{file}", file);
        replace_all(w, "{line}", std::to_string(ln));
        replace_all(w, "{column}", std::to_string(col));
    }
    return words;
}

std::string script_class_name(std::string_view stem) {
    std::string out;
    bool upper = true;
    for (char c : stem) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u)) {
            out += upper ? static_cast<char>(std::toupper(u)) : c;
            upper = false;
        } else {
            upper = true;
        }
    }
    if (out.empty()) return "Script";
    if (std::isdigit(static_cast<unsigned char>(out[0]))) out.insert(0, "Script");
    return out;
}

std::string script_template(std::string_view name) {
    const std::string n(name);
    return std::format(R"lua(-- {0}: attach it to an entity (drag it onto the entity, or select the entity and
-- double-click this script). Fields set here appear in the Inspector and can be changed per entity.
-- Callbacks and the scene API: docs/SCRIPTING.md and gamut.d.luau (autocomplete in VS Code).
local {0} = {{}}
{0}.speed = 2

-- Called once, before the first update.
function {0}:start()
end

-- Called every frame; dt is the frame time in seconds.
function {0}:update(dt)
end

-- Optional callbacks: uncomment the ones you need.
-- function {0}:fixed_update(dt) end          -- every physics step
-- function {0}:on_trigger_enter(other) end   -- another collider entered this trigger
-- function {0}:on_collision_enter(other) end -- a physics contact began

return {0}
)lua",
                       n);
}

} // namespace gamut::editor
