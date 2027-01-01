// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/process.hpp"

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;

#if !defined(_WIN32)
// POSIX-only for now: these use /bin/sh and cat. The Windows implementation compiles in CI but is
// not yet exercised by a test (needs a cmd.exe-based echo child).

TEST_CASE("process: line round trip through a child") {
    auto child = process::ChildProcess::spawn({{"cat"}});
    REQUIRE(child);
    auto& c = *child.value();
    CHECK(c.running());
    REQUIRE(c.write_line("hello"));
    REQUIRE(c.write("wor"));
    REQUIRE(c.write("ld\r\nsecond\n"));
    auto a = c.read_line(5000);
    REQUIRE(a);
    REQUIRE(a->has_value());
    CHECK(**a == "hello");
    auto b = c.read_line(5000);
    REQUIRE(b);
    CHECK(b->value() == "world"); // CR stripped
    CHECK(c.read_line(5000)->value() == "second");
    // Nothing more yet: a zero timeout polls.
    auto none = c.read_line(0);
    REQUIRE(none);
    CHECK_FALSE(none->has_value());
    c.close_stdin();
    auto end = c.read_line(5000);
    CHECK_FALSE(end); // EOF
    CHECK(c.wait(5000) == 0);
    CHECK_FALSE(c.running());
}

TEST_CASE("process: exact byte reads mix with line reads") {
    auto child = process::ChildProcess::spawn({{"cat"}});
    REQUIRE(child);
    auto& c = *child.value();
    REQUIRE(c.write("Content-Length: 5\r\n\r\nab"));
    CHECK(c.read_line(5000)->value() == "Content-Length: 5");
    CHECK(c.read_line(5000)->value().empty());
    auto none = c.read_bytes(5, 0); // only 2 of 5 bytes so far
    REQUIRE(none);
    CHECK_FALSE(none->has_value());
    REQUIRE(c.write("c\nde"));
    auto body = c.read_bytes(5, 5000);
    REQUIRE(body);
    CHECK(body->value() == "abc\nd");
    c.close_stdin();
    CHECK(c.read_bytes(1, 5000)->value() == "e");
    CHECK_FALSE(c.read_bytes(1, 5000)); // EOF
    CHECK(c.wait(5000) == 0);
}

TEST_CASE("process: large lines are reassembled") {
    auto child = process::ChildProcess::spawn({{"cat"}});
    REQUIRE(child);
    std::string big(3u * 1024u * 1024u, 'x');
    big[12345] = 'y';
    // Write from this thread in pieces while reading (cat echoes as it goes; pipes are ~64 KiB).
    auto& c = *child.value();
    std::string got;
    std::size_t sent = 0;
    while (sent < big.size()) {
        const std::size_t n = std::min<std::size_t>(32768, big.size() - sent);
        REQUIRE(c.write(std::string_view(big).substr(sent, n)));
        sent += n;
        (void)c.read_line(0); // drain into the internal buffer without completing a line
    }
    REQUIRE(c.write("\n"));
    auto line = c.read_line(10000);
    REQUIRE(line);
    REQUIRE(line->has_value());
    CHECK(line->value().size() == big.size());
    CHECK(line->value() == big);
}

TEST_CASE("process: exit codes, partial output and missing programs") {
    auto child = process::ChildProcess::spawn({{"sh", "-c", "printf 'no newline'; exit 3"}});
    REQUIRE(child);
    auto& c = *child.value();
    auto r = c.read_line(5000);
    REQUIRE_FALSE(r);
    CHECK(r.error().message.find("no newline") != std::string::npos);
    CHECK(c.wait(5000) == 3);

    auto missing = process::ChildProcess::spawn({{"gamut-definitely-not-a-program"}});
    CHECK_FALSE(missing);
    CHECK_FALSE(process::ChildProcess::spawn({}));
    CHECK(process::find_executable("sh"));
}

TEST_CASE("process: read_to_end returns all output including a last line without a newline") {
    auto child = process::ChildProcess::spawn({{"sh", "-c", "printf 'a\\nb\\n\\nlast'; exit 0"}});
    REQUIRE(child);
    auto& c = *child.value();
    auto first = c.read_line(5000);
    REQUIRE(first);
    CHECK(first->value() == "a");
    auto rest = c.read_to_end(5000);
    REQUIRE(rest);
    REQUIRE(rest->has_value());
    CHECK(**rest == "b\n\nlast");
    CHECK(c.wait(5000) == 0);

    // A child that keeps its output open times out and keeps what arrived.
    auto slow = process::ChildProcess::spawn({{"cat"}});
    REQUIRE(slow);
    REQUIRE((*slow)->write("partial"));
    auto none = (*slow)->read_to_end(50);
    REQUIRE(none);
    CHECK_FALSE(none->has_value());
    (*slow)->close_stdin();
    auto all = (*slow)->read_to_end(5000);
    REQUIRE(all);
    CHECK(all->value() == "partial");

    process::LaunchOptions joined{{"sh", "-c", "echo out; echo err >&2; echo out2"}};
    joined.stderr_to_stdout = true;
    auto both = process::ChildProcess::spawn(joined);
    REQUIRE(both);
    auto text = (*both)->read_to_end(5000);
    REQUIRE(text);
    CHECK(text->value() == "out\nerr\nout2\n");

    process::LaunchOptions limited{{"sh", "-c", "printf '0123456789'"}};
    limited.max_line_bytes = 4;
    auto big = process::ChildProcess::spawn(limited);
    REQUIRE(big);
    CHECK_FALSE((*big)->read_to_end(5000));
}

TEST_CASE("process: writing to a dead child is an error, not SIGPIPE") {
    auto child = process::ChildProcess::spawn({{"sh", "-c", "exit 0"}});
    REQUIRE(child);
    auto& c = *child.value();
    CHECK(c.wait(5000) == 0);
    std::string chunk(1u << 20, 'z');
    CHECK_FALSE(c.write(chunk));
}

TEST_CASE("process: kill and working directory") {
    auto child = process::ChildProcess::spawn({{"sh", "-c", "pwd; sleep 30"}, "/"});
    REQUIRE(child);
    auto& c = *child.value();
    auto line = c.read_line(5000);
    REQUIRE(line);
    CHECK(line->value() == "/");
    c.kill();
    CHECK_FALSE(c.running());
    CHECK(c.exit_code().value_or(0) == 128 + 9);
}

TEST_CASE("process: line length limit") {
    process::LaunchOptions o;
    o.args = {"sh", "-c", "head -c 5000 /dev/zero | tr '\\0' a; echo"};
    o.max_line_bytes = 1000;
    auto child = process::ChildProcess::spawn(o);
    REQUIRE(child);
    // A busy CI machine may time out (ok, no line) before the child has written 1000 bytes; keep
    // reading until the limit trips. The over-long line must never come back as a value.
    bool failed = false;
    for (int i = 0; i < 20 && !failed; ++i) {
        auto r = child.value()->read_line(5000);
        if (!r) failed = true;
        else REQUIRE_FALSE(r->has_value());
    }
    CHECK(failed);
}
#endif
