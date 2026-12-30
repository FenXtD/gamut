// SPDX-License-Identifier: Apache-2.0
// In-game developer console (ADR-1001). See dev_console.hpp.
#include "gamut/player/dev_console.hpp"
#include "gamut/core/memory.hpp"
#include "gamut/ai/ai.hpp"

#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/runtime/builtin_fonts.hpp"
#include "gamut/text/text.hpp"

#include <imgui.h>
#include <imgui_internal.h> // ImFontAtlasTextureBlockConvert / QueueUpload (ADR-1566)

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <filesystem>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace gamut::player {

namespace {

bool is_continuation(unsigned char c) noexcept { return (c & 0xC0u) == 0x80u; }

std::size_t prev_char(const std::string& s, std::size_t i) noexcept {
    if (i == 0) return 0;
    --i;
    while (i > 0 && is_continuation(static_cast<unsigned char>(s[i]))) --i;
    return i;
}

std::size_t next_char(const std::string& s, std::size_t i) noexcept {
    if (i >= s.size()) return s.size();
    ++i;
    while (i < s.size() && is_continuation(static_cast<unsigned char>(s[i]))) ++i;
    return i;
}

bool word_char(char c) noexcept { return c != ' ' && c != ';'; }

// Removes the console toggle characters (backquote and tilde) and control bytes from typed text.
std::string clean_text(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '`' || c == '~' || u < 0x20 || u == 0x7F) continue;
        out.push_back(c);
    }
    return out;
}

// Longest prefix shared by every name.
std::string common_prefix(const std::vector<std::string>& names) {
    if (names.empty()) return {};
    std::string p = names.front();
    for (const auto& n : names) {
        std::size_t i = 0;
        while (i < p.size() && i < n.size() && p[i] == n[i]) ++i;
        p.resize(i);
    }
    return p;
}

} // namespace

void ConsoleLogSink::write(const log::Record& record) {
    std::lock_guard lock(mutex_);
    // Bounded so a closed console in a chatty game cannot grow without limit.
    if (pending_.size() >= 4096) pending_.erase(pending_.begin(), pending_.begin() + 1024);
    pending_.push_back(record);
}

std::vector<log::Record> ConsoleLogSink::take() {
    std::lock_guard lock(mutex_);
    return std::exchange(pending_, {});
}

DevConsole::DevConsole(cvar::Registry& registry, std::size_t scrollback, std::size_t history)
    : registry_(registry), scrollback_(std::max<std::size_t>(scrollback, 1)), history_cap_(std::max<std::size_t>(history, 1)) {}

void DevConsole::set_open(bool open) noexcept {
    open_ = open;
    if (open_) scroll_ = 0;
}

void DevConsole::push_line(Line line) {
    // Multi-line text (help, find) becomes one console line per text line.
    std::size_t start = 0;
    for (;;) {
        const std::size_t nl = line.text.find('\n', start);
        Line part{line.text.substr(start, nl == std::string::npos ? std::string::npos : nl - start), line.level, line.echo};
        lines_.push_back(std::move(part));
        if (scroll_ > 0) ++scroll_; // keep the view where the user scrolled it
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    while (lines_.size() > scrollback_) lines_.pop_front();
    scroll_ = std::min(scroll_, lines_.empty() ? std::size_t{0} : lines_.size() - 1);
}

void DevConsole::print(std::string text, log::Level level) { push_line({std::move(text), level, false}); }

void DevConsole::add_log(const log::Record& record) {
    if (record.level < min_level_) return;
    std::string text = record.category.empty() ? record.message : "[" + record.category + "] " + record.message;
    push_line({std::move(text), record.level, false});
}

void DevConsole::pump(ConsoleLogSink& sink) {
    for (const auto& r : sink.take()) add_log(r);
}

void DevConsole::clear() noexcept {
    lines_.clear();
    scroll_ = 0;
}

void DevConsole::insert(std::string_view text) {
    if (text.empty()) return;
    line_.insert(caret_, text);
    caret_ += text.size();
    suggestions_.clear();
}

void DevConsole::erase_before() {
    if (caret_ == 0) return;
    const std::size_t p = prev_char(line_, caret_);
    line_.erase(p, caret_ - p);
    caret_ = p;
    suggestions_.clear();
}

void DevConsole::erase_after() {
    if (caret_ >= line_.size()) return;
    const std::size_t n = next_char(line_, caret_);
    line_.erase(caret_, n - caret_);
    suggestions_.clear();
}

void DevConsole::history_step(int dir) {
    if (history_.empty()) return;
    if (history_pos_ == history_.size()) draft_ = line_;
    if (dir < 0) {
        if (history_pos_ == 0) return;
        --history_pos_;
    } else {
        if (history_pos_ >= history_.size()) return;
        ++history_pos_;
    }
    line_ = history_pos_ == history_.size() ? draft_ : history_[history_pos_];
    caret_ = line_.size();
    suggestions_.clear();
}

void DevConsole::complete() {
    // Complete the last word of the last command on the line (after any ';').
    std::size_t start = caret_;
    while (start > 0 && word_char(line_[start - 1])) --start;
    // Only the first word of a command is a name; later words are arguments, except after
    // help/reset/toggle/find which take a name.
    std::size_t cmd_start = line_.rfind(';', start == 0 ? 0 : start - 1);
    cmd_start = cmd_start == std::string::npos ? 0 : cmd_start + 1;
    while (cmd_start < start && line_[cmd_start] == ' ') ++cmd_start;
    if (cmd_start != start) {
        const std::size_t sp = line_.find(' ', cmd_start);
        const std::string first = line_.substr(cmd_start, sp == std::string::npos ? std::string::npos : sp - cmd_start);
        const bool takes_name = first == "help" || first == "reset" || first == "toggle";
        // Second word only.
        const bool second = sp != std::string::npos && line_.find_first_not_of(' ', sp) == start;
        if (!takes_name || !second) {
            suggestions_.clear();
            return;
        }
    }
    const std::string prefix = line_.substr(start, caret_ - start);
    std::vector<std::string> names = registry_.complete(prefix);
    if (names.empty()) {
        suggestions_.clear();
        return;
    }
    std::string fill = names.size() == 1 ? names.front() + " " : common_prefix(names);
    if (fill.size() > prefix.size()) {
        line_.replace(start, caret_ - start, fill);
        caret_ = start + fill.size();
    }
    if (names.size() > 1) {
        suggestions_ = std::move(names);
    } else {
        suggestions_.clear();
    }
}

void DevConsole::submit(std::string_view text) {
    std::string cmd(text);
    while (!cmd.empty() && cmd.back() == ' ') cmd.pop_back();
    std::size_t lead = 0;
    while (lead < cmd.size() && cmd[lead] == ' ') ++lead;
    cmd.erase(0, lead);
    line_.clear();
    caret_ = 0;
    draft_.clear();
    suggestions_.clear();
    scroll_ = 0;
    if (cmd.empty()) {
        history_pos_ = history_.size();
        return;
    }
    if (history_.empty() || history_.back() != cmd) history_.push_back(cmd);
    if (history_.size() > history_cap_) history_.erase(history_.begin(), history_.begin() + static_cast<std::ptrdiff_t>(history_.size() - history_cap_));
    history_pos_ = history_.size();
    push_line({"> " + cmd, log::Level::Info, true});
    if (cmd == "clear" && !registry_.has_command("clear")) {
        clear();
        return;
    }
    auto r = registry_.execute(cmd);
    if (!r) {
        print(r.error().message, log::Level::Error);
    } else if (!r->empty()) {
        print(std::move(r).value());
    }
}

bool DevConsole::handle(const ConsoleInput& in) {
    if (in.toggle) {
        toggle();
        return true;
    }
    if (!open_) return false;
    if (in.escape) {
        if (!line_.empty()) {
            line_.clear();
            caret_ = 0;
            suggestions_.clear();
            history_pos_ = history_.size();
        } else {
            set_open(false);
        }
        return true;
    }
    if (in.ctrl && in.key_l) {
        clear();
        return true;
    }
    if (in.ctrl && in.key_u) {
        line_.erase(0, caret_);
        caret_ = 0;
        suggestions_.clear();
        return true;
    }
    if (!in.ctrl) insert(clean_text(in.text));
    if (in.backspace) erase_before();
    if (in.del) erase_after();
    if (in.left) {
        if (in.ctrl) {
            while (caret_ > 0 && !word_char(line_[caret_ - 1])) --caret_;
            while (caret_ > 0 && word_char(line_[caret_ - 1])) --caret_;
        } else {
            caret_ = prev_char(line_, caret_);
        }
    }
    if (in.right) {
        if (in.ctrl) {
            while (caret_ < line_.size() && !word_char(line_[caret_])) ++caret_;
            while (caret_ < line_.size() && word_char(line_[caret_])) ++caret_;
        } else {
            caret_ = next_char(line_, caret_);
        }
    }
    if (in.home) caret_ = 0;
    if (in.end) caret_ = line_.size();
    if (in.up) history_step(-1);
    if (in.down) history_step(+1);
    if (in.page_up) scroll_ = std::min(scroll_ + page_lines_, lines_.empty() ? std::size_t{0} : lines_.size() - 1);
    if (in.page_down) scroll_ = scroll_ > page_lines_ ? scroll_ - page_lines_ : 0;
    if (in.tab) complete();
    if (in.enter) submit(line_);
    return true;
}

ConsoleInput DevConsole::read_input(const platform::InputState& state, float dt) {
    using platform::Key;
    ConsoleInput in;
    in.toggle = state.key_pressed(Key::Grave);
    in.escape = state.key_pressed(Key::Escape);
    in.enter = state.key_pressed(Key::Enter);
    in.tab = state.key_pressed(Key::Tab);
    in.ctrl = state.key_down(Key::LeftCtrl) || state.key_down(Key::RightCtrl);
    in.key_l = state.key_pressed(Key::L);
    in.key_u = state.key_pressed(Key::U);
    in.text = state.text_input();
    // Editing keys repeat while held, like a text field.
    static constexpr std::array kRepeat{Key::Backspace, Key::Delete, Key::Left, Key::Right, Key::Up,
                                        Key::Down,      Key::PageUp, Key::PageDown};
    std::array<bool*, kRepeat.size()> out{&in.backspace, &in.del, &in.left, &in.right, &in.up, &in.down, &in.page_up, &in.page_down};
    repeat_.resize(kRepeat.size());
    constexpr float kDelay = 0.4f, kRate = 0.035f;
    const float step = std::clamp(dt, 0.0f, 0.25f);
    if (state.touches().size() >= 3) {
        touch_hold_ += step;
        if (!touch_fired_ && touch_hold_ >= kConsoleTouchHold) {
            in.toggle = true;
            touch_fired_ = true;
        }
    } else {
        touch_hold_ = 0;
        touch_fired_ = false;
    }
    for (std::size_t i = 0; i < kRepeat.size(); ++i) {
        Repeat& r = repeat_[i];
        if (state.key_pressed(kRepeat[i])) {
            *out[i] = true;
            r.held = 0;
            r.next = kDelay;
        } else if (state.key_down(kRepeat[i])) {
            r.held += step;
            if (r.held >= r.next) {
                *out[i] = true;
                r.next = std::max(r.next + kRate, r.held); // at most one repeat per frame
            }
        } else {
            r = {};
        }
    }
    in.home = state.key_pressed(Key::Home);
    in.end = state.key_pressed(Key::End);
    return in;
}

Status DevConsole::load_history(const fs::Path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return {};
    auto text = fs::read_text(path, 1u << 20);
    if (!text) return std::move(text).error();
    history_.clear();
    std::size_t start = 0;
    const std::string& t = *text;
    while (start <= t.size()) {
        std::size_t nl = t.find('\n', start);
        if (nl == std::string::npos) nl = t.size();
        std::string l = t.substr(start, nl - start);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (!l.empty()) history_.push_back(std::move(l));
        start = nl + 1;
    }
    if (history_.size() > history_cap_) history_.erase(history_.begin(), history_.begin() + static_cast<std::ptrdiff_t>(history_.size() - history_cap_));
    history_pos_ = history_.size();
    return {};
}

Status DevConsole::save_history(const fs::Path& path) const {
    std::string text;
    for (const auto& h : history_) {
        text += h;
        text += '\n';
    }
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    return fs::write_text_atomic(path, text);
}

std::shared_ptr<text::FontStack> console_font_stack() {
    auto stack = std::make_shared<text::FontStack>();
    const auto add = [&](std::span<const unsigned char> bytes, const char* name) {
        auto face = text::Font::create({bytes.data(), bytes.size()}, name, false);
        if (face) stack->add(std::move(face).value());
    };
    add(runtime::detail::inter_Medium(), "Inter Medium");
    add(runtime::detail::inter_Medium_latin_ext(), "Inter Medium Latin Extended");
    add(runtime::detail::inter_Medium_cyrillic(), "Inter Medium Cyrillic");
    add(runtime::detail::inter_Medium_greek(), "Inter Medium Greek");
    return stack;
}

// ADR-1566: each distinct non-ASCII line at a size is rasterised once with text::rasterize_text
// (HarfBuzz shaping, SheenBidi reordering, system-font fallback) into a custom rectangle of the
// current Dear ImGui font atlas, which the UI backend already uploads, and drawn as an image tinted
// with the line's colour. Rectangles unused for kEvictFrames frames are given back once more than
// kKeep lines are held.
struct DevConsole::ShapedLines {
    static constexpr std::size_t kKeep = 64;
    static constexpr std::uint64_t kEvictFrames = 120;
    static constexpr std::uint32_t kMaxWidth = 2048;
    struct Entry {
        ImFontAtlasRectId id{ImFontAtlasRectId_Invalid};
        int w{0}, h{0};
        float advance{0};
        std::uint32_t pad{0};
        std::uint64_t used{0};
    };
    ImGuiContext* ctx{nullptr};
    ImFontAtlas* atlas{nullptr};
    std::shared_ptr<text::FontStack> fonts;
    std::unordered_map<std::string, Entry> entries;
    std::uint64_t frame{0};

    ~ShapedLines() { release(); }
    void release() {
        if (atlas && ctx && ImGui::GetCurrentContext() == ctx)
            for (auto& [k, e] : entries)
                if (e.id != ImFontAtlasRectId_Invalid) atlas->RemoveCustomRect(e.id);
        entries.clear();
    }
    void begin_frame() {
        ImGuiContext* now = ImGui::GetCurrentContext();
        ImFontAtlas* now_atlas = now ? ImGui::GetIO().Fonts : nullptr;
        if (now != ctx || now_atlas != atlas) {
            release();
            ctx = now;
            atlas = now_atlas;
        }
        ++frame;
        if (entries.size() <= kKeep) return;
        for (auto it = entries.begin(); it != entries.end();) {
            if (frame - it->second.used > kEvictFrames) {
                if (atlas && it->second.id != ImFontAtlasRectId_Invalid) atlas->RemoveCustomRect(it->second.id);
                it = entries.erase(it);
            } else {
                ++it;
            }
        }
    }
    // The line's atlas entry, rasterising it on first use; nullptr when it cannot be drawn so
    // (no atlas, no glyphs, the atlas is full), and the caller falls back to Dear ImGui's font.
    const Entry* get(std::string_view s, float size) {
        if (!atlas) return nullptr;
        std::string key = std::format("{:.1f}", size);
        key.push_back('\0');
        key.append(s);
        if (auto it = entries.find(key); it != entries.end()) {
            ImFontAtlasRect r;
            if (it->second.id == ImFontAtlasRectId_Invalid) {
                it->second.used = frame;
                return nullptr; // remembered failure
            }
            if (atlas->GetCustomRect(it->second.id, &r)) {
                it->second.used = frame;
                return &it->second;
            }
            entries.erase(it); // the atlas was rebuilt: rasterise again
        }
        Entry e;
        e.used = frame;
        if (!fonts) fonts = console_font_stack();
        if (auto system = text::SystemFonts::shared()) fonts->extend_from_system(s, *system);
        text::LayoutOptions lo;
        lo.size = size;
        e.pad = 1;
        const text::TextBitmap bmp = text::rasterize_text(*fonts, s, lo, text::TextAlign::Left, e.pad, kMaxWidth);
        ImFontAtlasRect r;
        if (!bmp.empty()) e.id = atlas->AddCustomRect(static_cast<int>(bmp.width), static_cast<int>(bmp.height), &r);
        if (e.id != ImFontAtlasRectId_Invalid) {
            ImTextureData* tex = atlas->TexData;
            ImFontAtlasTextureBlockConvert(bmp.coverage.data(), ImTextureFormat_Alpha8, static_cast<int>(bmp.width),
                                           static_cast<unsigned char*>(tex->GetPixelsAt(r.x, r.y)), tex->Format, tex->GetPitch(),
                                           static_cast<int>(bmp.width), static_cast<int>(bmp.height));
            ImFontAtlasTextureBlockQueueUpload(atlas, tex, r.x, r.y, r.w, r.h);
            e.w = static_cast<int>(bmp.width);
            e.h = static_cast<int>(bmp.height);
            e.advance = static_cast<float>(bmp.width) - 2.0f * static_cast<float>(e.pad);
        }
        auto [it, inserted] = entries.insert_or_assign(std::move(key), e);
        return it->second.id == ImFontAtlasRectId_Invalid ? nullptr : &it->second;
    }
    // Draws `s` with its top-left at `pos`; false when the caller should use Dear ImGui's font.
    bool draw(ImDrawList* dl, std::string_view s, float size, ImVec2 pos, ImU32 col, float* advance = nullptr) {
        const Entry* e = get(s, size);
        ImFontAtlasRect r;
        if (!e || !atlas->GetCustomRect(e->id, &r)) return false;
        const float p = static_cast<float>(e->pad);
        dl->AddImage(atlas->TexRef, {pos.x - p, pos.y - p}, {pos.x - p + static_cast<float>(e->w), pos.y - p + static_cast<float>(e->h)},
                     r.uv0, r.uv1, col);
        if (advance) *advance = e->advance;
        return true;
    }
};

DevConsole::ShapedLines& DevConsole::shaped_lines() {
    if (!shaped_) shaped_ = std::make_shared<ShapedLines>();
    return *shaped_;
}

void draw_dev_console(ImDrawList* dl, DevConsole& console, float width, float height, float scale, double time,
                      float height_fraction) {
    if (!dl || !console.is_open() || width <= 0 || height <= 0) return;
    scale = std::clamp(scale, 0.5f, 4.0f);
    ImFont* font = ImGui::GetFont();
    DevConsole::ShapedLines& shaped = console.shaped_lines();
    shaped.begin_frame();
    const float size = std::round(15.0f * scale);
    const float pad = std::round(8.0f * scale);
    const float line_h = std::round(size * 1.25f);
    const float panel_h = std::clamp(height * std::clamp(height_fraction, 0.1f, 1.0f), line_h * 4 + pad * 3, height);
    dl->AddRectFilled({0, 0}, {width, panel_h}, IM_COL32(12, 14, 18, 225));
    dl->AddLine({0, panel_h}, {width, panel_h}, IM_COL32(194, 65, 12, 255), std::max(1.0f, 2.0f * scale));

    const auto color_of = [](const DevConsole::Line& l) -> ImU32 {
        if (l.echo) return IM_COL32(150, 200, 255, 255);
        switch (l.level) {
        case log::Level::Error:
        case log::Level::Fatal: return IM_COL32(255, 110, 100, 255);
        case log::Level::Warn: return IM_COL32(255, 205, 90, 255);
        case log::Level::Trace:
        case log::Level::Debug: return IM_COL32(150, 150, 160, 255);
        default: return IM_COL32(225, 228, 235, 255);
        }
    };

    // Input line at the bottom of the panel, suggestions above it, scrollback above those.
    const float input_y = panel_h - pad - line_h;
    const std::vector<std::string>& sugg = console.suggestions();
    std::string sugg_text;
    for (std::size_t i = 0; i < sugg.size() && i < 24; ++i) {
        if (i) sugg_text += "   ";
        sugg_text += sugg[i];
    }
    if (sugg.size() > 24) sugg_text += std::format("   (+{} more)", sugg.size() - 24);
    const float sugg_h = sugg_text.empty() ? 0.0f : line_h;
    const float log_bottom = input_y - pad * 0.5f - sugg_h;
    const std::size_t rows = static_cast<std::size_t>(std::max(1.0f, std::floor((log_bottom - pad) / line_h)));
    console.set_page_lines(rows > 1 ? rows - 1 : 1);

    const auto& lines = console.lines();
    const std::size_t end = lines.size() > console.scroll() ? lines.size() - console.scroll() : 0;
    const std::size_t begin = end > rows ? end - rows : 0;
    float y = log_bottom - static_cast<float>(end - begin) * line_h;
    dl->PushClipRect({0, 0}, {width, log_bottom}, true);
    for (std::size_t i = begin; i < end; ++i, y += line_h) {
        const auto& l = lines[i];
        if (console_needs_shaping(l.text) && shaped.draw(dl, l.text, size, {pad, y}, color_of(l))) continue;
        dl->AddText(font, size, {pad, y}, color_of(l), l.text.data(), l.text.data() + l.text.size());
    }
    dl->PopClipRect();
    if (console.scroll() > 0) {
        const std::string more = std::format("-- {} newer line{} below (PageDown) --", console.scroll(), console.scroll() == 1 ? "" : "s");
        const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, more.c_str());
        dl->AddText(font, size, {width - pad - ts.x, log_bottom - line_h}, IM_COL32(194, 65, 12, 255), more.c_str());
    }
    if (!sugg_text.empty())
        dl->AddText(font, size, {pad, input_y - sugg_h}, IM_COL32(160, 170, 185, 255), sugg_text.c_str());

    dl->AddRectFilled({0, input_y - pad * 0.25f}, {width, panel_h}, IM_COL32(24, 27, 34, 240));
    const char* prompt = "> ";
    const float prompt_w = font->CalcTextSizeA(size, FLT_MAX, 0, prompt).x;
    dl->AddText(font, size, {pad, input_y}, IM_COL32(194, 65, 12, 255), prompt);
    const std::string& text = console.line();
    // ADR-1566: typed non-ASCII text is shaped too; the caret sits after the shaped prefix.
    const bool shape_input = console_needs_shaping(text);
    float caret_x = font->CalcTextSizeA(size, FLT_MAX, 0, text.data(), text.data() + console.caret()).x;
    if (shape_input) {
        const std::string_view before(text.data(), console.caret());
        if (before.empty()) caret_x = 0;
        else if (const auto* e = shaped.get(before, size)) caret_x = e->advance;
    }
    // Keep the caret visible on long lines by shifting the text left.
    const float avail = width - pad * 2 - prompt_w;
    const float shift = caret_x > avail - size ? caret_x - (avail - size) : 0.0f;
    const float tx = pad + prompt_w - shift;
    dl->PushClipRect({pad + prompt_w, input_y}, {width - pad, input_y + line_h}, true);
    if (!shape_input || !shaped.draw(dl, text, size, {tx, input_y}, IM_COL32(240, 242, 246, 255)))
        dl->AddText(font, size, {tx, input_y}, IM_COL32(240, 242, 246, 255), text.data(), text.data() + text.size());
    if (std::fmod(time, 1.0) < 0.6)
        dl->AddRectFilled({tx + caret_x, input_y + 1}, {tx + caret_x + std::max(1.0f, scale * 1.5f), input_y + size + 2},
                          IM_COL32(240, 242, 246, 255));
    dl->PopClipRect();
}

bool console_enabled(std::string_view setting, bool packaged) noexcept {
    if (setting == "off") return false;
    if (setting == "always") return true;
    return !packaged;
}

Result<std::string> resolve_scene_name(std::span<const std::string> scenes, std::string_view query) {
    constexpr std::string_view kExt = ".vscene";
    if (query.empty()) return Error{ErrorCode::InvalidArgument, "name a scene (scene.list shows them)"};
    const auto lower = [](std::string_view s) {
        std::string out(s);
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    const std::string q = lower(query);
    const std::string q_ext = q.ends_with(kExt) ? q : q + std::string(kExt);
    // Exact path (with or without the extension), then a unique file name, then a unique substring.
    for (const auto& s : scenes)
        if (lower(s) == q || lower(s) == q_ext) return s;
    std::vector<std::string> by_name, by_part;
    for (const auto& s : scenes) {
        const std::string l = lower(s);
        const auto slash = l.rfind('/');
        const std::string file = slash == std::string::npos ? l : l.substr(slash + 1);
        if (file == q_ext) by_name.push_back(s);
        if (l.find(q) != std::string::npos) by_part.push_back(s);
    }
    if (by_name.size() == 1) return by_name.front();
    if (by_name.empty() && by_part.size() == 1) return by_part.front();
    const auto& close = by_name.empty() ? by_part : by_name;
    if (close.empty()) return Error{ErrorCode::NotFound, std::format("no scene matches '{}' (scene.list shows them)", query)};
    std::string list;
    for (std::size_t i = 0; i < close.size() && i < 6; ++i) list += (i ? ", " : "") + close[i];
    if (close.size() > 6) list += std::format(" and {} more", close.size() - 6);
    return Error{ErrorCode::InvalidArgument, std::format("'{}' matches {} scenes: {}", query, close.size(), list)};
}

std::vector<std::string> register_game_commands(cvar::Registry& registry, GameConsoleHooks hooks) {
    std::vector<std::string> names;
    const auto command = [&](std::string name, std::string help, cvar::Command fn) {
        if (registry.add_command(name, std::move(help), std::move(fn)).ok()) names.push_back(std::move(name));
    };
    auto h = std::make_shared<GameConsoleHooks>(std::move(hooks));
    if (h->current_scene)
        command("scene.current", "print the running scene", [h](std::span<const std::string>) -> Result<std::string> {
            const std::string s = h->current_scene();
            return s.empty() ? std::string("no scene is running") : s;
        });
    if (h->scenes)
        command("scene.list", "list the project's scenes: scene.list [filter]", [h](std::span<const std::string> args) -> Result<std::string> {
            std::string out;
            std::size_t n = 0;
            const std::string current = h->current_scene ? h->current_scene() : std::string();
            for (const auto& s : h->scenes()) {
                if (!args.empty() && s.find(args[0]) == std::string::npos) continue;
                out += (n++ ? "\n" : "") + s + (s == current ? "  (running)" : "");
            }
            return n ? out : std::string(args.empty() ? "the project has no scenes" : "no scene matches");
        });
    if (h->load_scene && h->scenes) {
        command("scene.load", "switch to a scene: scene.load <path or name> [key=value ...]",
                [h](std::span<const std::string> args) -> Result<std::string> {
            if (args.empty()) return Error{ErrorCode::InvalidArgument, "usage: scene.load <scene> [key=value ...] (scene.list shows them)"};
            const auto scenes = h->scenes();
            auto path = resolve_scene_name(scenes, args[0]);
            if (!path) return std::move(path).error();
            auto params = parse_scene_params(args.subspan(1));
            if (!params) return std::move(params).error();
            const bool with = params->is_object();
            GAMUT_TRY_STATUS(h->load_scene(*path, std::move(*params)));
            return "loading " + *path + (with ? std::format(" with {} param{}", args.size() - 1, args.size() == 2 ? "" : "s") : "");
        });
        if (h->current_scene)
            command("scene.reload", "restart the running scene: scene.reload [key=value ...] (no pairs keep its params)",
                    [h](std::span<const std::string> args) -> Result<std::string> {
                const std::string s = h->current_scene();
                if (s.empty()) return Error{ErrorCode::InvalidArgument, "no scene is running"};
                auto params = parse_scene_params(args);
                if (!params) return std::move(params).error();
                json::Value p = args.empty() && h->scene_params ? h->scene_params() : std::move(*params);
                GAMUT_TRY_STATUS(h->load_scene(s, std::move(p)));
                return "reloading " + s;
            });
    }
    if (registry.add_bool("game.paused", false, "freeze game time (the frame keeps drawing)")) names.emplace_back("game.paused");
    if (h->gravity && h->set_gravity)
        command("physics.gravity", "show or set gravity: physics.gravity [x y z | y]", [h](std::span<const std::string> args) -> Result<std::string> {
            if (!args.empty()) {
                if (args.size() != 1 && args.size() != 3)
                    return Error{ErrorCode::InvalidArgument, "usage: physics.gravity [x y z] or physics.gravity <y>"};
                float v[3] = {0, 0, 0};
                for (std::size_t i = 0; i < args.size(); ++i) {
                    char* end = nullptr;
                    v[i] = std::strtof(args[i].c_str(), &end);
                    if (end == args[i].c_str() || *end != '\0' || !std::isfinite(v[i]) || std::fabs(v[i]) > 1000.0f)
                        return Error{ErrorCode::InvalidArgument, std::format("physics.gravity: '{}' is not a number from -1000 to 1000", args[i])};
                }
                h->set_gravity(args.size() == 1 ? math::Vec3{0, v[0], 0} : math::Vec3{v[0], v[1], v[2]});
            }
            const math::Vec3 g = h->gravity();
            return std::format("gravity {:.3g} {:.3g} {:.3g} m/s2", g.x, g.y, g.z);
        });
    if (h->gravity_2d && h->set_gravity_2d)
        command("physics.gravity2d", "show or set 2D gravity: physics.gravity2d [x y | y]", [h](std::span<const std::string> args) -> Result<std::string> {
            if (!args.empty()) {
                if (args.size() > 2) return Error{ErrorCode::InvalidArgument, "usage: physics.gravity2d [x y] or physics.gravity2d <y>"};
                float v[2] = {0, 0};
                for (std::size_t i = 0; i < args.size(); ++i) {
                    char* end = nullptr;
                    v[i] = std::strtof(args[i].c_str(), &end);
                    if (end == args[i].c_str() || *end != '\0' || !std::isfinite(v[i]) || std::fabs(v[i]) > 1000.0f)
                        return Error{ErrorCode::InvalidArgument, std::format("physics.gravity2d: '{}' is not a number from -1000 to 1000", args[i])};
                }
                h->set_gravity_2d(args.size() == 1 ? math::Vec2{0, v[0]} : math::Vec2{v[0], v[1]});
            }
            const math::Vec2 g = h->gravity_2d();
            return std::format("2D gravity {:.3g} {:.3g} m/s2", g.x, g.y);
        });
    if (h->stats)
        command("stats", "print frame rate, entities and memory of the running game", [h](std::span<const std::string>) -> Result<std::string> {
            return h->stats();
        });
    return names;
}

Result<json::Value> parse_scene_params(std::span<const std::string> words) {
    if (words.empty()) return json::Value{};
    if (words.size() > 64) return Error{ErrorCode::InvalidArgument, "scene params: at most 64 key=value pairs"};
    json::Object out;
    for (const auto& w : words) {
        const auto eq = w.find('=');
        if (eq == std::string::npos || eq == 0)
            return Error{ErrorCode::InvalidArgument, std::format("scene params: '{}' is not key=value", w)};
        const std::string key = w.substr(0, eq);
        const std::string text = w.substr(eq + 1);
        json::Value v;
        if (text == "true") v = true;
        else if (text == "false") v = false;
        else if (text == "null") v = nullptr;
        else if (text.starts_with('[') || text.starts_with('{')) {
            // A JSON array or object (ADR-1205): spawn=[1,2,0] or "boss={\"hp\":3}".
            json::ParseLimits limits;
            limits.max_depth = 16;
            auto parsed = json::parse(text, limits);
            if (!parsed)
                return Error{ErrorCode::InvalidArgument, std::format("scene params: '{}': {}", key, parsed.error().message)};
            v = std::move(*parsed);
        } else {
            char* end = nullptr;
            const double d = text.empty() ? 0.0 : std::strtod(text.c_str(), &end);
            if (!text.empty() && end && *end == '\0' && std::isfinite(d) && text.find_first_of("xXpP") == std::string::npos)
                v = d;
            else
                v = text;
        }
        // Dotted keys build nested objects (ADR-1205): spawn.x=3 spawn.y=1 gives {spawn: {x, y}}.
        json::Object* obj = &out;
        std::size_t from = 0;
        for (;;) {
            const std::size_t dot = key.find('.', from);
            const std::string part = key.substr(from, dot == std::string::npos ? std::string::npos : dot - from);
            if (part.empty())
                return Error{ErrorCode::InvalidArgument, std::format("scene params: '{}' has an empty name part", key)};
            json::Value* slot = nullptr;
            for (auto& [k, existing] : *obj)
                if (k == part) slot = &existing;
            if (dot == std::string::npos) {
                if (slot) return Error{ErrorCode::InvalidArgument, std::format("scene params: '{}' is given twice", key)};
                obj->emplace_back(part, std::move(v));
                break;
            }
            if (!slot) {
                obj->emplace_back(part, json::Value{json::Object{}});
                slot = &obj->back().second;
            } else if (!slot->is_object()) {
                return Error{ErrorCode::InvalidArgument,
                             std::format("scene params: '{}' is a value and cannot also hold '{}'", key.substr(0, dot), key)};
            }
            obj = &slot->as_object();
            from = dot + 1;
        }
    }
    return json::Value{std::move(out)};
}

std::string format_cpu_memory(const CpuMemoryParts& m) {
    const std::uint64_t known = m.scripts + m.components + m.entities + m.audio;
    const std::uint64_t other = m.resident > known ? m.resident - known : 0;
    return std::format("CPU: scripts {}, components {}, entities {}, audio {}, other {}", memory::format_megabytes(m.scripts),
                       memory::format_megabytes(m.components), memory::format_megabytes(m.entities),
                       memory::format_megabytes(m.audio), memory::format_megabytes(other));
}

std::string format_net_status(const net::NetDiagnostics& d) {
    std::string s = std::format("{} {}", net::to_string(d.role), d.status.empty() ? (d.connected ? "connected" : "not connected") : d.status);
    if (d.role == net::Role::Client) s += std::format(", {:.0f} ms round trip", d.rtt_ms);
    else s += std::format(", {} client{}", d.clients, d.clients == 1 ? "" : "s");
    s += std::format(", {:.1f} kB/s up, {:.1f} kB/s down, {} entities, tick {}, {}", d.send_kbps / 8.0f, d.receive_kbps / 8.0f, d.entities,
                     d.tick, d.encrypted ? "encrypted" : "unencrypted");
    return s;
}

void GpuFrameTimes::add(std::span<const rhi::GpuPassTiming> timings) {
    for (const rhi::GpuPassTiming& t : timings) {
        if (t.frame < frame_) continue; // a straggler of a frame already summed
        if (t.frame > frame_) {
            if (frame_ != 0 && !passes_.empty()) {
                last_frame_ = frame_;
                last_passes_ = std::move(passes_);
                last_total_ = 0;
                for (const auto& p : last_passes_) last_total_ += p.second;
            }
            passes_.clear();
            frame_ = t.frame;
        }
        const auto it = std::find_if(passes_.begin(), passes_.end(), [&](const auto& p) { return p.first == t.label; });
        if (it != passes_.end()) it->second += t.ms;
        else passes_.emplace_back(t.label, t.ms);
    }
}

std::string GpuFrameTimes::summary(std::size_t top) const {
    if (!has_frame()) return "GPU timing pending";
    std::vector<std::pair<std::string, double>> p = last_passes_;
    std::sort(p.begin(), p.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string s = std::format("GPU {:.1f} ms", last_total_);
    for (std::size_t i = 0; i < std::min(top, p.size()); ++i) s += std::format("{}{} {:.1f}", i == 0 ? " (" : ", ", p[i].first, p[i].second);
    if (top > 0 && !p.empty()) s += ")";
    return s;
}

Result<ScreenshotRequest> parse_screenshot_args(std::span<const std::string> args) {
    ScreenshotRequest r;
    bool named = false, scaled = false;
    for (const std::string& a : args) {
        if (a == "noui") {
            r.ui = false;
        } else if (a.size() == 2 && (a[0] == 'x' || a[0] == 'X') && a[1] >= '1' && a[1] <= '4') {
            if (scaled) return Error{ErrorCode::InvalidArgument, "screenshot: give one scale (x1 to x4)"};
            r.scale = static_cast<std::uint32_t>(a[1] - '0');
            scaled = true;
        } else {
            if (named) return Error{ErrorCode::InvalidArgument, "usage: screenshot [name] [noui] [x2|x3|x4]"};
            r.name = a;
            named = true;
        }
    }
    return r;
}

std::uint32_t screenshot_scale(std::uint32_t scale, std::uint32_t w, std::uint32_t h) noexcept {
    std::uint32_t k = std::max<std::uint32_t>(scale, 1u);
    while (k > 1 && (static_cast<std::uint64_t>(w) * k > kMaxScreenshotSide || static_cast<std::uint64_t>(h) * k > kMaxScreenshotSide)) --k;
    return k;
}

Result<fs::Path> screenshot_path(const fs::Path& dir, std::string_view name) {
    if (name.empty()) {
        for (int i = 1; i <= 9999; ++i) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "screenshot_%04d.png", i);
            std::error_code ec;
            if (!std::filesystem::exists(dir / buf, ec)) return dir / buf;
        }
        return Error{ErrorCode::AlreadyExists, "screenshot: 9999 screenshots already exist; pass a name"};
    }
    if (name.size() > 120 || name == "." || name == ".." || name.find("..") != std::string_view::npos)
        return Error{ErrorCode::InvalidArgument, std::format("screenshot: '{}' is not a usable file name", name)};
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || c == '_' ||
                        c == '-' || c == '.' || c == ' ';
        if (!ok)
            return Error{ErrorCode::InvalidArgument,
                         std::format("screenshot: '{}' may only use letters, digits, space, '_', '-' and '.'", name)};
    }
    fs::Path file{std::string(name)};
    if (!file.has_extension()) file += ".png";
    return dir / file;
}

std::string fps_overlay_text(float fps, float frame_ms) {
    return std::format("{:.0f} fps  {:.1f} ms", std::max(0.0f, fps), std::max(0.0f, frame_ms));
}

void draw_fps_overlay(ImDrawList* dl, float fps, float frame_ms, float width, float scale) {
    if (!dl || width <= 0) return;
    scale = std::clamp(scale, 0.5f, 4.0f);
    const std::string text = fps_overlay_text(fps, frame_ms);
    ImFont* font = ImGui::GetFont();
    const float size = std::round(15.0f * scale);
    const float pad = std::round(6.0f * scale);
    const ImVec2 ext = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
    const ImVec2 lo{width - ext.x - pad * 3, pad};
    dl->AddRectFilled(lo, {width - pad, lo.y + ext.y + pad * 2}, IM_COL32(12, 14, 18, 190), 3.0f * scale);
    const ImU32 color = fps >= 55.0f ? IM_COL32(140, 230, 140, 255)
                        : fps >= 28.0f ? IM_COL32(255, 205, 90, 255)
                                       : IM_COL32(255, 110, 100, 255);
    dl->AddText(font, size, {lo.x + pad, lo.y + pad}, color, text.c_str());
}

std::size_t debug_draw_lines(scene::Scene& scene, bool colliders, bool navmesh, std::vector<physics::DebugLine>& out,
                             physics::CollisionMeshCache* meshes, bool ai) {
    const std::size_t before = out.size();
    if (colliders) physics::collider_lines(scene, out, {}, meshes);
    if (navmesh)
        if (const navigation::NavigationSystem* nav = navigation::navigation_of(scene)) {
            std::vector<navigation::DebugLine> lines;
            nav->debug_lines(lines);
            out.reserve(out.size() + lines.size());
            for (const navigation::DebugLine& l : lines) out.push_back({l.a, l.b, l.color});
        }
    if (ai)
        if (const ai::AiSystem* a = ai::ai_of(scene)) {
            std::vector<ai::DebugLine> lines;
            a->debug_lines(scene, lines);
            out.reserve(out.size() + lines.size());
            for (const ai::DebugLine& l : lines) out.push_back({l.a, l.b, l.color});
        }
    if (out.size() > before + kMaxDebugDrawLines) out.resize(before + kMaxDebugDrawLines);
    return out.size() - before;
}

} // namespace gamut::player
