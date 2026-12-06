#pragma once
// Gateway users and logon authentication.
//
// Users file: one user per line; blank lines and lines starting with '#' are
// ignored.
//
//   # username,token_sha256,participant_id,role[,limit=value...]
//   alice,2bb80d537b1da3e38bd30361aa855686bde0eacd7162fef6a25fe97bf527a25b,101,trader,max_open=50
//   ops,6b86b273ff34fce19d6b804eff5a3f5747ada4eaa22f1d49c01e52ddb7875b4b,1,admin
//
//   username        1-16 characters from [A-Za-z0-9_.-]
//   token_sha256    SHA-256 of the user's token as 64 hex digits; the token
//                   itself is never stored (`lob_gateway --hash-token` prints
//                   the digest of a token read from stdin)
//   participant_id  1..4294967295: the owner id the gateway stamps on the
//                   user's orders.  Several users may share one (the traders
//                   of one firm), and self-trade prevention then spans them.
//   role            trader, or admin (may also halt and resume symbols)
//
// Optional pre-trade risk limits (see Risk.h) override the gateway defaults
// for that user; 0 means no limit:
//   max_qty=N           largest order quantity
//   max_notional=P      largest price × quantity of one order (a price, e.g. 250000.00)
//   max_open=N          most resting orders at once, across the user's sessions
//
// Tokens travel in clear text inside the Logon message, as in most binary
// exchange protocols: run the gateway on a trusted network or behind a TLS
// terminator.  Use long random tokens (e.g. `openssl rand -hex 16`).

#include "lob/Sha256.h"
#include "lob/Types.h"
#include "lob/net/Risk.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace lob::net {

enum class Role : std::uint8_t { TRADER, ADMIN };

struct User {
    std::string    name;
    Sha256::Digest token_sha256{};
    OwnerId        participant{0};
    Role           role{Role::TRADER};
    RiskOverrides  risk;
};

class UserDirectory {
public:
    struct Error {
        std::size_t line{0};
        std::string message;
    };
    struct Parsed {
        std::vector<User>  users;
        std::vector<Error> errors;   // includes duplicate usernames
    };

    // Parses the text of a users file.
    [[nodiscard]] static Parsed parse(std::string_view text);
    // Reads and parses a users file.  Throws std::runtime_error naming the
    // file and line on any error, or if the file cannot be read or has no users.
    [[nodiscard]] static UserDirectory load(const std::string& path);

    UserDirectory() = default;
    // Throws std::invalid_argument on an invalid or duplicate user.
    explicit UserDirectory(const std::vector<User>& users);

    // The user, if `token` hashes to their stored digest; nullptr otherwise.
    // The token is hashed even for unknown names, so the time taken does not
    // tell which names exist.
    [[nodiscard]] const User* authenticate(std::string_view name, std::string_view token) const noexcept;

    [[nodiscard]] std::size_t size() const noexcept { return users_.size(); }

    [[nodiscard]] static bool validName(std::string_view name) noexcept;

private:
    std::map<std::string, User, std::less<>> users_;
};

}  // namespace lob::net
