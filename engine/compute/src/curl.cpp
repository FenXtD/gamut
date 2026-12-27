// SPDX-License-Identifier: Apache-2.0
// HttpTransport over the system curl (ADR-0508). Same approach as gamut::library's client:
// headers (which may carry credentials) go through a private 0600 --config file, never argv.
#include "gamut/compute/compute.hpp"
#include "gamut/core/process.hpp"

#include <cstdio>
#include <filesystem>
#include <format>
#include <random>

namespace gamut::compute {
namespace {
fs::Path temp_file(std::string_view tag) {
    std::random_device rd;
    std::error_code ec;
    fs::Path dir = std::filesystem::temp_directory_path(ec);
    return dir / std::format("gamut-compute-{}-{:08x}{:08x}", tag, rd(), rd());
}
void remove_quietly(const fs::Path& p) {
    std::error_code ec;
    std::filesystem::remove(p, ec);
}
// Owner-only from creation (fs::create_private): opening the file and then narrowing its mode left
// a window in which another local user could open the credential headers (ADR-1305).
Status write_private(const fs::Path& p, std::string_view text) {
    if (!fs::create_private(p, text)) {
        remove_quietly(p);
        return make_error(ErrorCode::IoError, "http: could not write a temporary file");
    }
    return {};
}
bool safe_url(std::string_view url) {
    if (url.rfind("https://", 0) != 0 || url.size() > 8192) return false;
    for (const char c : url)
        if (static_cast<unsigned char>(c) <= 0x20 || c == '"' || c == '\\' || static_cast<unsigned char>(c) == 0x7f) return false;
    return true;
}

class CurlTransport final : public HttpTransport {
public:
    Result<std::string> get(const HttpRequest& r) override { return text_of(r, nullptr, {}); }
    Result<std::string> post(const HttpRequest& r, std::string_view content_type, std::string_view body) override {
        const fs::Path data = temp_file("body");
        if (auto st = write_private(data, body); !st) return st.error();
        HttpRequest req = r;
        req.headers.emplace_back("Content-Type", std::string(content_type));
        auto out = text_of(req, &data, {});
        remove_quietly(data);
        return out;
    }
    Status download(const HttpRequest& r, const fs::Path& dest) override { return transfer(r, dest, nullptr); }

private:
    Result<std::string> text_of(const HttpRequest& r, const fs::Path* body, int) {
        const fs::Path tmp = temp_file("resp");
        if (auto st = transfer(r, tmp, body); !st) return st.error();
        auto text = fs::read_text(tmp, r.max_bytes + 1);
        remove_quietly(tmp);
        return text;
    }
    Status transfer(const HttpRequest& r, const fs::Path& dest, const fs::Path* body) {
        if (!safe_url(r.url)) return make_error(ErrorCode::InvalidArgument, "http: only https:// URLs are allowed");
        auto curl = process::find_executable("curl");
        if (!curl) return make_error(ErrorCode::Unsupported, "http: the 'curl' program was not found on PATH");
        std::string cfg_text;
        for (const auto& [name, value] : r.headers) {
            const std::string h = name + ": " + value;
            if (h.find_first_of("\r\n") != std::string::npos || h.find('\0') != std::string::npos)
                return make_error(ErrorCode::InvalidArgument, "http: invalid header");
            std::string q = "\"";
            for (const char c : h) {
                if (c == '\\' || c == '"') q.push_back('\\');
                q.push_back(c);
            }
            cfg_text += "header = " + q + "\"\n";
        }
        const fs::Path cfg = temp_file("cfg"), err = temp_file("err"), part = dest.string() + ".part";
        if (!cfg_text.empty())
            if (auto st = write_private(cfg, cfg_text); !st) return st;
        std::error_code ec;
        if (dest.has_parent_path()) std::filesystem::create_directories(dest.parent_path(), ec);
        process::LaunchOptions lo;
        lo.args = {curl.value(), "--silent", "--show-error", "--location", "--fail-with-body", "--proto", "=https", "--proto-redir", "=https",
                   "--max-redirs", "8", "--connect-timeout", "20", "--max-time", std::to_string(std::max(5, r.timeout_seconds)),
                   "--max-filesize", std::to_string(r.max_bytes), "--user-agent", "Gamut-compute/1", "--stderr", err.string(),
                   "--output", part.string()};
        if (!cfg_text.empty()) {
            lo.args.push_back("--config");
            lo.args.push_back(cfg.string());
        }
        if (body) {
            lo.args.push_back("--data-binary");
            lo.args.push_back("@" + body->string());
        }
        if (r.no_proxy) {
            lo.args.push_back("--noproxy");
            lo.args.push_back("*");
        }
        lo.args.push_back("--url");
        lo.args.push_back(r.url);
        lo.discard_stderr = true;
        auto child = process::ChildProcess::spawn(lo);
        if (!child) {
            remove_quietly(cfg);
            return child.error();
        }
        (*child)->close_stdin();
        std::optional<int> code;
        while (!(code = (*child)->wait(200))) {}
        remove_quietly(cfg);
        if (*code != 0) {
            auto e = fs::read_text(err, 4096);
            auto b = fs::read_text(part, 2048);
            remove_quietly(err);
            remove_quietly(part);
            std::string detail = e ? *e : std::string{};
            while (!detail.empty() && (detail.back() == '\n' || detail.back() == '\r')) detail.pop_back();
            // Response bodies of failed API calls help diagnose (no credentials are echoed in them).
            if (b && !b->empty()) detail += " body: " + b->substr(0, 600);
            // URLs may carry signed tokens (download links): report the host only.
            std::string host = r.url.substr(8, r.url.find('/', 8) - 8);
            return make_error(*code == 63 ? ErrorCode::LimitExceeded : ErrorCode::NetworkError,
                              std::format("http: {} failed (curl {}): {}", host, *code, detail));
        }
        remove_quietly(err);
        std::filesystem::rename(part, dest, ec);
        if (ec) {
            remove_quietly(part);
            return make_error(ErrorCode::IoError, "http: could not move the download into place");
        }
        return {};
    }
};
} // namespace

std::unique_ptr<HttpTransport> make_curl_transport() { return std::make_unique<CurlTransport>(); }

} // namespace gamut::compute
