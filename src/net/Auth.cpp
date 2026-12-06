#include "lob/net/Auth.h"

#include "lob/MessageParser.h"

#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace lob::net {

namespace {

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char x = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        const char y = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (x != y) return false;
    }
    return true;
}

template <class T>
bool parseCount(std::string_view s, T& out) noexcept {
    std::uint64_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc() || end != s.data() + s.size() || v > std::numeric_limits<T>::max())
        return false;
    out = static_cast<T>(v);
    return true;
}

// Parses a `key=value` risk limit; returns an error message or "".
std::string parseLimit(std::string_view attr, RiskOverrides& r) {
    const std::size_t eq = attr.find('=');
    if (eq == std::string_view::npos) return "expected limit=value after the role";
    const std::string_view key = trim(attr.substr(0, eq));
    const std::string_view val = trim(attr.substr(eq + 1));
    if (iequals(key, "max_qty")) {
        Qty q = 0;
        if (!parseCount(val, q)) return "invalid max_qty";
        r.max_order_qty = q;
    } else if (iequals(key, "max_notional")) {
        const auto p = MessageParser::parsePrice(val);
        if (!p) return "invalid max_notional (expected a price, e.g. 250000.00)";
        r.max_notional = *p;
    } else if (iequals(key, "max_open")) {
        std::uint32_t n = 0;
        if (!parseCount(val, n)) return "invalid max_open";
        r.max_open_orders = n;
    } else {
        return "unknown limit " + std::string(key) + " (expected max_qty, max_notional or max_open)";
    }
    return {};
}

// Parses one non-blank, non-comment line; returns an error message or "".
std::string parseUser(std::string_view line, User& u) {
    std::vector<std::string_view> f;
    for (;;) {
        const std::size_t comma = line.find(',');
        f.push_back(trim(line.substr(0, comma)));
        if (comma == std::string_view::npos) break;
        line.remove_prefix(comma + 1);
    }
    if (f.size() < 4) return "expected username,token_sha256,participant_id,role[,limit=value...]";
    if (!UserDirectory::validName(f[0])) return "invalid username (1-16 characters from A-Z a-z 0-9 _ . -)";
    const auto digest = Sha256::fromHex(f[1]);
    if (!digest) return "invalid token_sha256 (expected 64 hex digits)";
    std::uint64_t id = 0;
    const auto [end, ec] = std::from_chars(f[2].data(), f[2].data() + f[2].size(), id);
    if (ec != std::errc() || end != f[2].data() + f[2].size() || f[2].empty() || id == 0 ||
        id > std::numeric_limits<OwnerId>::max())
        return "invalid participant_id (expected 1-4294967295)";
    Role role{};
    if (iequals(f[3], "trader")) {
        role = Role::TRADER;
    } else if (iequals(f[3], "admin")) {
        role = Role::ADMIN;
    } else {
        return "invalid role (expected trader or admin)";
    }
    RiskOverrides risk;
    for (std::size_t i = 4; i < f.size(); ++i)
        if (std::string err = parseLimit(f[i], risk); !err.empty()) return err;
    u = User{std::string(f[0]), *digest, static_cast<OwnerId>(id), role, risk};
    return {};
}

}  // namespace

bool UserDirectory::validName(std::string_view name) noexcept {
    if (name.empty() || name.size() > 16) return false;
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '.' || c == '-';
        if (!ok) return false;
    }
    return true;
}

UserDirectory::Parsed UserDirectory::parse(std::string_view text) {
    Parsed      out;
    std::size_t line_no = 0;
    while (!text.empty()) {
        const std::size_t nl   = text.find('\n');
        const auto        line = trim(text.substr(0, nl));
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        ++line_no;
        if (line.empty() || line.front() == '#') continue;
        User u;
        if (std::string err = parseUser(line, u); !err.empty()) {
            out.errors.push_back(Error{line_no, std::move(err)});
            continue;
        }
        bool dup = false;
        for (const User& seen : out.users) dup = dup || seen.name == u.name;
        if (dup) {
            out.errors.push_back(Error{line_no, "duplicate username " + u.name});
            continue;
        }
        out.users.push_back(std::move(u));
    }
    return out;
}

UserDirectory UserDirectory::load(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read users file " + path);
    std::ostringstream text;
    text << in.rdbuf();
    const Parsed parsed = parse(text.str());
    if (!parsed.errors.empty()) {
        const Error& e = parsed.errors.front();
        throw std::runtime_error("users file " + path + ":" + std::to_string(e.line) + ": " + e.message);
    }
    if (parsed.users.empty()) throw std::runtime_error("users file " + path + " lists no users");
    return UserDirectory(parsed.users);
}

UserDirectory::UserDirectory(const std::vector<User>& users) {
    for (const User& u : users) {
        if (!validName(u.name) || u.participant == 0)
            throw std::invalid_argument("UserDirectory: invalid user " + u.name);
        if (!users_.emplace(u.name, u).second)
            throw std::invalid_argument("UserDirectory: duplicate username " + u.name);
    }
}

const User* UserDirectory::authenticate(std::string_view name, std::string_view token) const noexcept {
    const Sha256::Digest given = Sha256::hash(token);
    const auto           it    = users_.find(name);
    if (it == users_.end()) return nullptr;
    return Sha256::equal(given, it->second.token_sha256) ? &it->second : nullptr;
}

}  // namespace lob::net
