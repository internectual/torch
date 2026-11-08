#pragma once
// DBProxy queries as the retail community UI sends them through IRC DBQA/DBQAX
// (wonemu.py DBProxyQuery, dispatched on (ordinal, array_query)). The query layer
// answers from the community store. Handlers are registered per ordinal; the
// ordinals not listed in `supportedQueries()` answer "Unsupported DBProxy query".
#include "won/won_emulator.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace won {

// The authenticated user a query runs as (an IRC connection's auth session).
struct DbSession {
    std::string username, provider;
    uint32_t userId = 0;
    int newsCategory = 105;  // remembered between news page requests
    std::string lastProfileUsername;  // the profile most recently returned (legacy tabs reuse it)
    std::string community = "native";  // which community answers this session: "native" | "tribesnext"
    std::shared_ptr<AccountCredentials> credentials;  // a TribesNext login's unlocked account key
};

struct DbQuery {
    Emulator& emulator;
    DbSession& session;
    uint64_t connection = 0;
    std::string arguments;           // the query's tab-separated arguments
    std::vector<std::string> fields; // the DBQAX header fields (id, ordinal, maxRows)
    int ordinal = 0;
    bool arrayQuery = false;
    int limit = 100;
};

struct DbResult {
    std::string status;  // "0\t<text>" success, "1\t<text>" failure
    std::string result;
    std::vector<std::string> rows;
    int code = 0;
    bool supported = true;
    std::string error;  // why a TribesNext robot query failed (logged; the client only sees the status)
};

using DbHandler = std::function<DbResult(DbQuery&)>;

// Runs one query; never throws.
DbResult runDbQuery(DbQuery& query);
// Whether a session of the given community may run this query (TribesNext sessions get the robot
// handlers plus a few native lookups; the rest answer "operation unavailable").
bool queryAllowedFor(const std::string& community, int ordinal, bool arrayQuery);
// The (ordinal, array) pairs with handlers.
std::vector<std::pair<int, bool>> supportedQueries();

}  // namespace won
