/*-------------------------------------------------------------------------
 *
 * Copyright(c) 2026, Amazon.com, Inc. or Its Affiliates. All rights reserved.
 *
 *-------------------------------------------------------------------------
 */

/**
 * @file portal_execution_test.cpp
 * @brief UseDeclareFetch portal execution against a scripted fake server.
 *
 * The fake server speaks just enough of the PostgreSQL v3 protocol (plain TCP,
 * no TLS) to run the driver's portal path end to end through the ODBC API:
 * SQLPrepare / SQLExecute / SQLExecDirect with bound parameters, batched
 * fetch, cursor close, statement drop and error paths. It records every
 * Parse, Bind, Execute and Close message, so each test checks which server
 * statement the driver bound, created or deallocated, not only the rows.
 * The shared unittest/fake_redshift_endpoint.hpp has no Parse, Bind or
 * Execute handling, so the portal path needs this server of its own.
 *
 * POSIX sockets only. The portal path is the same code on every platform.
 */

#ifndef WIN32

#include <gtest/gtest.h>

#include <sql.h>
#include <sqlext.h>

#include <rsodbc.h>  // RS_STMT_INFO / RS_CONN_INFO and libpqPortalClose, for the lock tests
#include "rslock.h"
#include "libpq-fe.h"  // PQexec, for the safety-net tests that end the transaction directly

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>
#include <string>
#include <chrono>
#include <thread>
#include <functional>
#include <vector>

// macOS has no MSG_NOSIGNAL; SO_NOSIGPIPE is set on the socket there instead.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace {

/** @brief Prefix of the statement names the driver creates for direct execution. */
const char *const OWNED_STMT_PREFIX = "_rs_stmt_";

/** @brief Statement text that makes the fake server fail Parse. */
const char *const FAIL_PARSE_MARKER = "fail_parse";
/** @brief Statement text that makes the fake server fail Bind. */
const char *const FAIL_BIND_MARKER = "fail_bind";
/** @brief Statement text that makes the fake server fail Execute. */
const char *const FAIL_EXECUTE_MARKER = "fail_execute";
/** @brief Statement text that makes Execute time out after the first batch. */
const char *const TIMEOUT_LATER_BATCH_MARKER = "timeout_later_batch";
/**
 * @brief Statement text that makes Execute wait, after the first batch, for a
 * cancel request on another connection, then fail with 57014.
 */
const char *const BLOCK_NEXT_BATCH_MARKER = "block_next_batch";
/**
 * @brief Like BLOCK_NEXT_BATCH_MARKER, but once the cancel request arrives the
 * batch fails with XX000 instead of 57014 (a failure that is not the cancel).
 */
const char *const BLOCK_NEXT_BATCH_OTHER_ERROR_MARKER = "block_next_batch_other_error";
/** @brief Protocol code of a cancel request, sent in place of the protocol version. */
const int CANCEL_REQUEST_CODE = 80877102;

/**
 * @brief Number of parameter markers: '?' count, or the highest $n.
 * @param sql Statement text
 * @return Parameter count the server reports for the statement
 */
int countParameterMarkers(const std::string &sql)
{
    int question = (int)std::count(sql.begin(), sql.end(), '?');
    int highest = 0;
    for (size_t at = sql.find('$'); at != std::string::npos; at = sql.find('$', at + 1))
    {
        int n = 0;
        size_t k = at + 1;
        while (k < sql.size() && isdigit((unsigned char)sql[k]))
        {
            n = n * 10 + (sql[k] - '0');
            k++;
        }
        highest = std::max(highest, n);
    }
    return std::max(question, highest);
}

/** @brief Appends a big-endian 32-bit integer. */
void putInt32(std::string *out, int value)
{
    unsigned int v = (unsigned int)value;
    out->push_back((char)((v >> 24) & 0xFF));
    out->push_back((char)((v >> 16) & 0xFF));
    out->push_back((char)((v >> 8) & 0xFF));
    out->push_back((char)(v & 0xFF));
}

/** @brief Appends a big-endian 16-bit integer. */
void putInt16(std::string *out, int value)
{
    out->push_back((char)((value >> 8) & 0xFF));
    out->push_back((char)(value & 0xFF));
}

/** @brief Reads a big-endian 32-bit integer. */
int getInt32(const unsigned char *p)
{
    return (int)(((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
                 ((unsigned int)p[2] << 8) | (unsigned int)p[3]);
}

/** @brief Reads a big-endian 16-bit integer. */
int getInt16(const unsigned char *p)
{
    return (short)(((unsigned int)p[0] << 8) | (unsigned int)p[1]);
}

/**
 * @brief Builds one backend message.
 * @param type Message type byte.
 * @param body Message body.
 * @return The framed message.
 */
std::string message(char type, const std::string &body)
{
    std::string out(1, type);
    putInt32(&out, (int)body.size() + 4);
    out += body;
    return out;
}

/** @brief Builds a NUL-terminated protocol string. */
std::string cstr(const std::string &s)
{
    return s + std::string(1, '\0');
}

/**
 * @brief Cursor over a frontend message body.
 */
struct Reader
{
    const unsigned char *p;
    const unsigned char *end;

    /** @brief Reads a NUL-terminated string. */
    std::string str()
    {
        const unsigned char *start = p;
        while (p < end && *p)
        {
            p++;
        }
        std::string s((const char *)start, (size_t)(p - start));
        if (p < end)
        {
            p++;
        }
        return s;
    }
    /** @brief Reads a 16-bit integer. */
    int i16()
    {
        if (end - p < 2)
        {
            return 0;
        }
        int v = getInt16(p);
        p += 2;
        return v;
    }
    /** @brief Reads a 32-bit integer. */
    int i32()
    {
        if (end - p < 4)
        {
            return 0;
        }
        int v = getInt32(p);
        p += 4;
        return v;
    }
    /** @brief Reads a single byte. */
    char byte()
    {
        return (p < end) ? (char)*p++ : '\0';
    }
};

/**
 * @brief A server-side portal: the rows left to send.
 */
struct FakePortal
{
    std::vector<int> rows;
    size_t next = 0;
};

/**
 * @brief Scripted single-connection server for the portal protocol.
 *
 * Every SELECT returns one int4 column. The row count comes from
 * "generate_series(1, N)" in the statement text (3 when absent). When the
 * first bound parameter is an integer K, only rows greater than K are
 * returned, mirroring "WHERE g > ?". An error inside a transaction aborts
 * it, as on a real server: until COMMIT or ROLLBACK (both roll back), every
 * Parse, Bind, Describe, Execute and query fails with 25P02.
 *
 * Like a real server it rejects a Parse that reuses the name of a live
 * statement (42P05) and a Bind that reuses the name of a live portal (42P03),
 * and it drops portals at Sync when no transaction is open.
 *
 * Each connection is served on its own thread, so a cancel request (a
 * second connection, as PQcancel opens one) is accepted while another
 * connection waits in Execute.
 */
class FakePortalServer
{
public:
    FakePortalServer()
    {
        m_listener = socket(AF_INET, SOCK_STREAM, 0);
        if (m_listener < 0)
        {
            return;
        }
        int on = 1;
        setsockopt(m_listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        socklen_t length = sizeof(addr);
        if (bind(m_listener, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
            listen(m_listener, 4) != 0 ||
            getsockname(m_listener, (struct sockaddr *)&addr, &length) != 0)
        {
            close(m_listener);
            m_listener = -1;
            return;
        }
        m_port = ntohs(addr.sin_port);
        m_thread = std::thread([this]() { run(); });
    }

    ~FakePortalServer()
    {
        m_stop = true;
        if (m_listener >= 0)
        {
            shutdown(m_listener, SHUT_RDWR);
            close(m_listener);
        }
        if (m_thread.joinable())
        {
            m_thread.join();
        }
    }

    /** @brief Makes every COMMIT fail (the transaction still ends) while on. */
    void rejectCommit(bool on) { m_rejectCommit = on; }

    /**
     * @brief Makes every COMMIT fail while on, and leaves the transaction open
     * (aborted, so only ROLLBACK ends it) with its portals.
     */
    void rejectCommitKeepTransaction(bool on) { m_rejectCommitKeep = on; }

    /** @brief Makes every "set statement_timeout" fail while on. */
    void rejectSetTimeout(bool on) { m_rejectSetTimeout = on; }

    /** @brief TRUE when the server is listening. */
    bool started() const { return m_port != 0; }
    /** @brief Port the server listens on. */
    int port() const { return m_port; }

    /** @brief Copy of every recorded protocol event, in order. */
    std::vector<std::string> events()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_events;
    }

    /** @brief Forgets the events recorded so far. */
    void clearEvents()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_events.clear();
    }

    /** @brief Number of events that start with prefix. */
    int count(const std::string &prefix)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return (int)std::count_if(m_events.begin(), m_events.end(),
                                  [&](const std::string &e) { return e.rfind(prefix, 0) == 0; });
    }

    /** @brief Index of the first event starting with prefix, or -1. */
    int indexOf(const std::string &prefix)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (size_t i = 0; i < m_events.size(); i++)
        {
            if (m_events[i].rfind(prefix, 0) == 0)
            {
                return (int)i;
            }
        }
        return -1;
    }

    /** @brief All events joined, for failure messages. */
    std::string dump()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::string out;
        for (const std::string &e : m_events)
        {
            out += "  " + e + "\n";
        }
        return out;
    }

private:
    void record(const std::string &event)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_events.push_back(event);
    }

    void run()
    {
        std::vector<std::thread> workers;
        while (!m_stop)
        {
            int client = accept(m_listener, NULL, NULL);
            if (client < 0)
            {
                break;
            }
            struct timeval timeout;
            timeout.tv_sec = 30;
            timeout.tv_usec = 0;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
            int noSigPipe = 1;
            setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif
            workers.emplace_back([this, client]() {
                serve(client);
                close(client);
            });
        }
        for (std::thread &worker : workers)
        {
            worker.join();
        }
    }

    bool readExact(int fd, unsigned char *buf, int n)
    {
        int have = 0;
        while (have < n)
        {
            ssize_t got = recv(fd, buf + have, (size_t)(n - have), 0);
            if (got <= 0)
            {
                return false;
            }
            have += (int)got;
        }
        return true;
    }

    bool sendAll(int fd, const std::string &data)
    {
        size_t sent = 0;
        while (sent < data.size())
        {
            ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0)
            {
                return false;
            }
            sent += (size_t)n;
        }
        return true;
    }

    static std::string readyForQuery(char status)
    {
        return message('Z', std::string(1, status));
    }

    static std::string errorResponse(const char *code, const std::string &text)
    {
        std::string body;
        body += 'S';
        body += cstr("ERROR");
        body += 'C';
        body += cstr(code);
        body += 'M';
        body += cstr(text);
        body += '\0';
        return message('E', body);
    }

    /**
     * @brief Queues an error and skips to Sync. Inside a transaction the
     *        error aborts it.
     */
    void fail(std::string *out, char *txStatus, bool *inError, const char *code,
              const std::string &text)
    {
        *out += errorResponse(code, text);
        *inError = true;
        if (*txStatus == 'T')
        {
            *txStatus = 'E';
        }
    }

    /** @brief The error every command gets in an aborted transaction. */
    static const char *abortedText()
    {
        return "current transaction is aborted, commands ignored until end of transaction block";
    }

    static std::string rowDescription()
    {
        std::string body;
        putInt16(&body, 1);
        body += cstr("g");
        putInt32(&body, 0);
        putInt16(&body, 0);
        putInt32(&body, 23); // int4
        putInt16(&body, 4);
        putInt32(&body, -1);
        putInt16(&body, 0);
        return message('T', body);
    }

    static std::string dataRow(int value)
    {
        std::string text = std::to_string(value);
        std::string body;
        putInt16(&body, 1);
        putInt32(&body, (int)text.size());
        body += text;
        return message('D', body);
    }

    static std::vector<int> rowsFor(const std::string &sql, const std::vector<std::string> &params,
                                    const std::vector<bool> &nulls)
    {
        int n = 3;
        std::smatch m;
        static const std::regex series("generate_series\\(1,\\s*(\\d+)\\)");
        if (std::regex_search(sql, m, series))
        {
            n = std::stoi(m[1].str());
        }
        int floor = 0;
        if (!params.empty() && !nulls[0])
        {
            char *end = NULL;
            long v = strtol(params[0].c_str(), &end, 10);
            if (end && *end == '\0')
            {
                floor = (int)v;
            }
        }
        std::vector<int> rows;
        for (int i = 1; i <= n; i++)
        {
            if (i > floor)
            {
                rows.push_back(i);
            }
        }
        return rows;
    }

    bool startup(int fd)
    {
        unsigned char len[4];
        if (!readExact(fd, len, 4))
        {
            return false;
        }
        int total = getInt32(len);
        if (total < 8 || total > 65536)
        {
            return false;
        }
        std::vector<unsigned char> rest((size_t)total - 4);
        if (!readExact(fd, rest.data(), total - 4))
        {
            return false;
        }

        if (total == 16 && getInt32(rest.data()) == CANCEL_REQUEST_CODE)
        {
            record("CANCEL");
            m_cancelRequested = true;
            return false;
        }

        std::string out = message('R', std::string("\0\0\0\0", 4)); // AuthenticationOk
        const char *params[][2] = {{"server_version", "8.0.2"},
                                   {"client_encoding", "UTF8"},
                                   {"standard_conforming_strings", "on"},
                                   {"integer_datetimes", "on"}};
        for (auto &p : params)
        {
            out += message('S', cstr(p[0]) + cstr(p[1]));
        }
        std::string key;
        putInt32(&key, 1);
        putInt32(&key, 2);
        out += message('K', key);
        out += readyForQuery('I');
        return sendAll(fd, out);
    }

    void serve(int fd)
    {
        if (!startup(fd))
        {
            return;
        }

        std::map<std::string, std::string> statements;
        std::map<std::string, FakePortal> portals;
        std::map<std::string, std::string> portalStmt; // portal name -> statement name
        char txStatus = 'I';
        bool inError = false;
        std::string out;

        for (;;)
        {
            unsigned char header[5];
            if (!readExact(fd, header, 5))
            {
                return;
            }
            char type = (char)header[0];
            int length = getInt32(header + 1) - 4;
            std::vector<unsigned char> body((size_t)std::max(length, 0));
            if (length > 0 && !readExact(fd, body.data(), length))
            {
                return;
            }
            Reader r{body.data(), body.data() + body.size()};

            if (type == 'X')
            {
                return;
            }

            if (inError && type != 'S')
            {
                continue; // skip until Sync after an error
            }

            switch (type)
            {
            case 'Q':
            {
                std::string sql = r.str();
                record("Q:" + sql);
                std::string upper = sql;
                std::transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
                bool endsTx = upper.rfind("COMMIT", 0) == 0 || upper.rfind("ROLLBACK", 0) == 0 ||
                              upper.rfind("END", 0) == 0;
                if (txStatus == 'E' && !endsTx)
                {
                    out += errorResponse("25P02", abortedText());
                }
                else if (txStatus == 'E')
                {
                    txStatus = 'I';
                    portals.clear();
                    out += message('C', cstr("ROLLBACK"));
                }
                else if (upper.rfind("BEGIN", 0) == 0)
                {
                    txStatus = 'T';
                    out += message('C', cstr("BEGIN"));
                }
                else if (m_rejectSetTimeout && upper.rfind("SET STATEMENT_TIMEOUT", 0) == 0)
                {
                    fail(&out, &txStatus, &inError, "XX000", "set rejected (fake)");
                    inError = false; // a simple query has no Sync to wait for
                }
                else if (m_rejectCommitKeep && upper.rfind("COMMIT", 0) == 0)
                {
                    txStatus = 'E';
                    out += errorResponse("XX000", "commit rejected, transaction kept (fake)");
                }
                else if (m_rejectCommit && upper.rfind("COMMIT", 0) == 0)
                {
                    txStatus = 'I';
                    portals.clear();
                    out += errorResponse("XX000", "commit rejected (fake)");
                }
                else if (upper.rfind("COMMIT", 0) == 0 || upper.rfind("ROLLBACK", 0) == 0 ||
                         upper.rfind("END", 0) == 0)
                {
                    txStatus = 'I';
                    portals.clear();
                    out += message('C', cstr(upper.rfind("ROLLBACK", 0) == 0 ? "ROLLBACK" : "COMMIT"));
                }
                else if (upper.rfind("SELECT", 0) == 0 || upper.rfind("WITH", 0) == 0)
                {
                    std::vector<int> rows = rowsFor(sql, {}, {});
                    out += rowDescription();
                    for (int v : rows)
                    {
                        out += dataRow(v);
                    }
                    out += message('C', cstr("SELECT " + std::to_string(rows.size())));
                }
                else
                {
                    out += message('C', cstr("SET"));
                }
                out += readyForQuery(txStatus);
                if (!sendAll(fd, out))
                {
                    return;
                }
                out.clear();
                break;
            }
            case 'P':
            {
                std::string name = r.str();
                std::string sql = r.str();
                int nTypes = r.i16();
                std::string types;
                for (int i = 0; i < nTypes; i++)
                {
                    types += (i ? "," : "") + std::to_string(r.i32());
                }
                record("P:" + name + ":" + std::to_string(nTypes) + ":" + types);
                if (txStatus == 'E')
                {
                    fail(&out, &txStatus, &inError, "25P02", abortedText());
                    break;
                }
                if (sql.find(FAIL_PARSE_MARKER) != std::string::npos)
                {
                    fail(&out, &txStatus, &inError, "42601", "syntax error (fake)");
                    break;
                }
                if (!name.empty() && statements.count(name))
                {
                    fail(&out, &txStatus, &inError, "42P05",
                         "prepared statement \"" + name + "\" already exists");
                    break;
                }
                statements[name] = sql;
                out += message('1', "");
                break;
            }
            case 'B':
            {
                std::string portal = r.str();
                std::string stmt = r.str();
                int nFormats = r.i16();
                for (int i = 0; i < nFormats; i++)
                {
                    r.i16();
                }
                int nParams = r.i16();
                std::vector<std::string> values;
                std::vector<bool> nulls;
                std::string shown;
                for (int i = 0; i < nParams; i++)
                {
                    int len = r.i32();
                    if (len < 0)
                    {
                        values.push_back("");
                        nulls.push_back(true);
                        shown += (i ? "," : "") + std::string("NULL");
                    }
                    else
                    {
                        std::string v((const char *)r.p, (size_t)len);
                        r.p += len;
                        values.push_back(v);
                        nulls.push_back(false);
                        shown += (i ? "," : "") + v;
                    }
                }
                record("B:" + portal + ":" + stmt + ":" + std::to_string(nParams) + ":" + shown);
                if (txStatus == 'E')
                {
                    fail(&out, &txStatus, &inError, "25P02", abortedText());
                    break;
                }
                auto it = statements.find(stmt);
                if (it == statements.end())
                {
                    fail(&out, &txStatus, &inError, "26000",
                         "prepared statement \"" + stmt + "\" does not exist");
                    break;
                }
                if (it->second.find(FAIL_BIND_MARKER) != std::string::npos)
                {
                    fail(&out, &txStatus, &inError, "22P02", "bind failed (fake)");
                    break;
                }
                if (!portal.empty() && portals.count(portal))
                {
                    fail(&out, &txStatus, &inError, "42P03",
                         "cursor \"" + portal + "\" already exists");
                    break;
                }
                FakePortal p;
                p.rows = rowsFor(it->second, values, nulls);
                portals[portal] = p;
                portalStmt[portal] = stmt;
                out += message('2', "");
                break;
            }
            case 'D':
            {
                char kind = r.byte();
                std::string name = r.str();
                record(std::string("D:") + kind + ":" + name);
                if (txStatus == 'E')
                {
                    fail(&out, &txStatus, &inError, "25P02", abortedText());
                    break;
                }
                if (kind == 'S')
                {
                    auto it = statements.find(name);
                    if (it == statements.end())
                    {
                        fail(&out, &txStatus, &inError, "26000", "prepared statement does not exist");
                        break;
                    }
                    std::string pd;
                    int nParams = countParameterMarkers(it->second);
                    putInt16(&pd, nParams);
                    for (int i = 0; i < nParams; i++)
                    {
                        putInt32(&pd, 23);
                    }
                    out += message('t', pd);
                }
                out += rowDescription();
                break;
            }
            case 'E':
            {
                std::string portal = r.str();
                int maxRows = r.i32();
                record("E:" + portal + ":" + std::to_string(maxRows));
                if (txStatus == 'E')
                {
                    fail(&out, &txStatus, &inError, "25P02", abortedText());
                    break;
                }
                auto it = portals.find(portal);
                if (it == portals.end())
                {
                    fail(&out, &txStatus, &inError, "34000", "portal does not exist");
                    break;
                }
                std::string stmtSql = statements[portalStmt[portal]];
                if (stmtSql.find(FAIL_EXECUTE_MARKER) != std::string::npos)
                {
                    fail(&out, &txStatus, &inError, "XX000", "execute failed (fake)");
                    break;
                }
                FakePortal &p = it->second;
                if (p.next > 0 && stmtSql.find(TIMEOUT_LATER_BATCH_MARKER) != std::string::npos)
                {
                    fail(&out, &txStatus, &inError, "57014",
                         "canceling statement due to statement timeout");
                    break;
                }
                if (p.next > 0 && stmtSql.find(BLOCK_NEXT_BATCH_MARKER) != std::string::npos)
                {
                    for (int waited = 0; waited < 500 && !m_cancelRequested; waited++)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    if (m_cancelRequested && stmtSql.find(BLOCK_NEXT_BATCH_OTHER_ERROR_MARKER) != std::string::npos)
                    {
                        m_cancelRequested = false;
                        fail(&out, &txStatus, &inError, "XX000", "internal error during batch (fake)");
                    }
                    else if (m_cancelRequested)
                    {
                        m_cancelRequested = false;
                        fail(&out, &txStatus, &inError, "57014",
                             "canceling statement due to user request");
                    }
                    else
                    {
                        fail(&out, &txStatus, &inError, "XX000", "no cancel request arrived (fake)");
                    }
                    break;
                }
                int sentRows = 0;
                while (p.next < p.rows.size() && (maxRows <= 0 || sentRows < maxRows))
                {
                    out += dataRow(p.rows[p.next++]);
                    sentRows++;
                }
                // Like Redshift, report PortalSuspended whenever the row limit
                // was reached, even if that was the last row; only a batch
                // that ended below the limit completes the portal.
                if (p.next < p.rows.size() || (maxRows > 0 && sentRows == maxRows))
                {
                    out += message('s', "");
                }
                else
                {
                    out += message('C', cstr("SELECT " + std::to_string(sentRows)));
                }
                break;
            }
            case 'C':
            {
                char kind = r.byte();
                std::string name = r.str();
                record(std::string("C:") + kind + ":" + name);
                if (kind == 'S')
                {
                    statements.erase(name);
                }
                else
                {
                    portals.erase(name);
                }
                out += message('3', "");
                break;
            }
            case 'H':
                if (!sendAll(fd, out))
                {
                    return;
                }
                out.clear();
                break;
            case 'S':
                inError = false;
                if (txStatus == 'I')
                {
                    portals.clear(); // a named portal outside a transaction ends at Sync
                }
                out += readyForQuery(txStatus);
                if (!sendAll(fd, out))
                {
                    return;
                }
                out.clear();
                break;
            default:
                record(std::string("?:") + type);
                break;
            }
        }
    }

    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_rejectCommit{false};
    std::atomic<bool> m_rejectCommitKeep{false};
    std::atomic<bool> m_rejectSetTimeout{false};
    std::atomic<bool> m_cancelRequested{false};
    std::mutex m_mutex;
    std::vector<std::string> m_events;
    int m_listener = -1;
    int m_port = 0;
};

/**
 * @brief Fixture: one fake server and one connected ODBC handle per test.
 */
class PortalExecutionTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(server.started()) << "fake server did not start";
        ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env), SQL_SUCCESS);
        SQLSetEnvAttr(env, SQL_ATTR_ODBC_VERSION, (SQLPOINTER)SQL_OV_ODBC3, 0);
        ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc), SQL_SUCCESS);
    }

    void TearDown() override
    {
        if (stmt != SQL_NULL_HSTMT)
        {
            SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        }
        if (dbc != SQL_NULL_HDBC)
        {
            SQLDisconnect(dbc);
            SQLFreeHandle(SQL_HANDLE_DBC, dbc);
        }
        if (env != SQL_NULL_HENV)
        {
            SQLFreeHandle(SQL_HANDLE_ENV, env);
        }
    }

    /**
     * @brief Connects to the fake server and allocates stmt.
     * @param extra More connection attributes, each ending with ';'.
     */
    void connect(const std::string &extra = "UseDeclareFetch=1;Fetch=2;FetchRefCursor=0;")
    {
        std::string connStr = "Driver=Amazon Redshift ODBC Driver;Server=127.0.0.1;Port=" +
                              std::to_string(server.port()) +
                              ";Database=dev;UID=u;PWD=p;SSLMode=disable;" + extra;
        SQLRETURN rc = SQLDriverConnect(dbc, NULL, (SQLCHAR *)connStr.c_str(), SQL_NTS, NULL, 0,
                                        NULL, SQL_DRIVER_NOPROMPT);
        ASSERT_TRUE(SQL_SUCCEEDED(rc)) << "connect failed: " << diag(SQL_HANDLE_DBC, dbc);
        ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt), SQL_SUCCESS);
    }

    /** @brief All diagnostic records of a handle as text. */
    static std::string diag(SQLSMALLINT type, SQLHANDLE handle)
    {
        std::string out;
        SQLCHAR state[6];
        SQLCHAR text[SQL_MAX_MESSAGE_LENGTH];
        SQLINTEGER native = 0;
        SQLSMALLINT len = 0;
        for (SQLSMALLINT rec = 1; SQLGetDiagRec(type, handle, rec, state, &native, text,
                                                sizeof(text), &len) == SQL_SUCCESS;
             rec++)
        {
            out += std::string((char *)state) + ": " + (char *)text + "\n";
        }
        return out;
    }

    /** @brief Binds one integer input parameter to value. */
    void bindInt(SQLINTEGER *value, SQLLEN *ind = NULL)
    {
        ASSERT_TRUE(SQL_SUCCEEDED(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_SLONG,
                                                   SQL_INTEGER, 0, 0, value, 0, ind)));
    }

    /** @brief SQLRowCount of stmt. */
    SQLLEN rowCount()
    {
        SQLLEN n = 0;
        EXPECT_TRUE(SQL_SUCCEEDED(SQLRowCount(stmt, &n)));
        return n;
    }

    /** @brief Fetches all remaining rows and returns column 1 values. */
    std::vector<int> fetchAll()
    {
        std::vector<int> values;
        SQLRETURN rc;
        while ((rc = SQLFetch(stmt)) != SQL_NO_DATA)
        {
            EXPECT_TRUE(SQL_SUCCEEDED(rc)) << diag(SQL_HANDLE_STMT, stmt);
            if (!SQL_SUCCEEDED(rc))
            {
                break;
            }
            SQLINTEGER v = 0;
            EXPECT_TRUE(SQL_SUCCEEDED(SQLGetData(stmt, 1, SQL_C_SLONG, &v, 0, NULL)));
            values.push_back(v);
        }
        return values;
    }

    /**
     * @brief Fetches from stmt until a fetch returns no row.
     * @param last Set to the return code of that fetch
     * @return Column 1 values of the rows that were fetched
     */
    std::vector<int> fetchUntilEnd(SQLRETURN *last)
    {
        std::vector<int> values;
        while (SQL_SUCCEEDED(*last = SQLFetch(stmt)))
        {
            SQLINTEGER v = 0;
            EXPECT_TRUE(SQL_SUCCEEDED(SQLGetData(stmt, 1, SQL_C_SLONG, &v, 0, NULL)));
            values.push_back(v);
        }
        return values;
    }

    /** @brief The cursor name of stmt, which names its SQLPrepare statement. */
    std::string cursorName()
    {
        SQLCHAR name[256] = {0};
        SQLSMALLINT len = 0;
        EXPECT_TRUE(SQL_SUCCEEDED(SQLGetCursorName(stmt, name, sizeof(name), &len)));
        return std::string((char *)name);
    }

    FakePortalServer server;
    SQLHENV env = SQL_NULL_HENV;
    SQLHDBC dbc = SQL_NULL_HDBC;
    SQLHSTMT stmt = SQL_NULL_HSTMT;
};

/**
 * @brief Consecutive integers, for comparing fetched rows.
 * @param from First value
 * @param to   Last value (inclusive)
 * @return from, from + 1, ..., to
 */
std::vector<int> range(int from, int to)
{
    std::vector<int> v;
    for (int i = from; i <= to; i++)
    {
        v.push_back(i);
    }
    return v;
}

/**
 * @brief An ASCII string as SQLWCHAR units, for the W functions.
 * @param text ASCII text
 * @return The units, NUL-terminated
 */
std::vector<SQLWCHAR> wide(const char *text)
{
    std::vector<SQLWCHAR> units;
    for (const char *c = text; *c; c++)
    {
        units.push_back((SQLWCHAR)(unsigned char)*c);
    }
    units.push_back(0);
    return units;
}

/**
 * @brief Name of the portal the driver opens for a statement handle.
 * @param handle Statement handle
 * @return "_rs_portal_<address>", as the driver names it
 */
std::string portalNameOf(SQLHSTMT handle)
{
    char name[64];
    snprintf(name, sizeof(name), "_rs_portal_%p", (void *)handle);
    return name;
}

} // namespace

/**
 * @brief SQLPrepare + SQLExecute with a parameter binds the application's
 * statement on a portal, fetches in batches, and keeps the statement on close.
 */
TEST_F(PortalExecutionTest, Prepared_WithParam_BindsAppStatementAndKeepsIt)
{
    connect();
    SQLINTEGER floor = 2;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 7) g WHERE g > ?", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    bindInt(&floor);
    std::string appStmt = cursorName();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1) << "the portal path was not used";
    EXPECT_EQ(fetchAll(), range(3, 7));

    EXPECT_EQ(server.count("P:" + std::string(OWNED_STMT_PREFIX)), 0)
        << "a prepared execution must not parse its own statement:\n" << server.dump();
    EXPECT_GE(server.indexOf("B:"), 0) << server.dump();
    EXPECT_EQ(server.count("B:_rs_portal_"), 1) << server.dump();
    EXPECT_GE(server.indexOf("B:_rs_portal_"), 0);
    EXPECT_NE(server.dump().find(":" + appStmt + ":1:2"), std::string::npos)
        << "Bind must name the SQLPrepare statement and carry the value:\n" << server.dump();
    EXPECT_GE(server.count("E:_rs_portal_"), 2) << "expected several batches:\n" << server.dump();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    EXPECT_EQ(server.count("C:S:"), 0)
        << "closing the cursor must not close any statement:\n" << server.dump();
    // Autocommit on: the COMMIT with the last batch ends the portal, so no
    // separate Close('P') is sent.
    EXPECT_EQ(server.count("C:P:_rs_portal_"), 0) << server.dump();
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();

    // Second execution with a new value reuses the statement.
    floor = 5;
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1);
    EXPECT_EQ(fetchAll(), range(6, 7));
    EXPECT_NE(server.dump().find(":" + appStmt + ":1:5"), std::string::npos) << server.dump();
}

/**
 * @brief SQLExecDirect with a parameter parses a driver-owned statement with
 * the parameter type and deallocates it with the portal.
 */
TEST_F(PortalExecutionTest, Direct_WithParam_ParsesOwnedStatementAndClosesIt)
{
    connect();
    SQLINTEGER floor = 1;
    bindInt(&floor);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 4) g WHERE g > ?", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1);
    EXPECT_EQ(fetchAll(), range(2, 4));

    EXPECT_EQ(server.count("P:" + std::string(OWNED_STMT_PREFIX)), 1) << server.dump();
    EXPECT_EQ(server.count("P:" + std::string(OWNED_STMT_PREFIX)),
              server.count("P:_rs_stmt_"));
    // Integer parameters are sent as unspecified (0), as on the non-portal path.
    EXPECT_NE(server.dump().find(":1:0\n"), std::string::npos)
        << "Parse must declare one parameter:\n" << server.dump();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    EXPECT_EQ(server.count("C:S:" + std::string(OWNED_STMT_PREFIX)), 1)
        << "the driver-owned statement must be closed with the portal:\n" << server.dump();
}

/**
 * @brief A VARCHAR parameter type reaches Parse as VARCHAR (OID 1043), so the
 * direct portal path forwards the same parameter types as the non-portal path.
 */
TEST_F(PortalExecutionTest, Direct_VarcharParam_TypeReachesParse)
{
    connect();
    char text[] = "abc";
    SQLLEN len = SQL_NTS;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR,
                                               10, 0, text, sizeof(text), &len)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g WHERE ? IS NOT NULL", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1);
    EXPECT_EQ(fetchAll(), range(1, 2));
    EXPECT_EQ(server.count("P:_rs_stmt_"), 1) << server.dump();
    EXPECT_NE(server.dump().find(":1:1043\n"), std::string::npos)
        << "Parse must carry the VARCHAR parameter type:\n" << server.dump();
    EXPECT_NE(server.dump().find(":1:abc\n"), std::string::npos)
        << "Bind must carry the text value:\n" << server.dump();
}

/**
 * @brief A NULL parameter is sent as SQL NULL in Bind.
 */
TEST_F(PortalExecutionTest, Prepared_NullParam_SentAsNull)
{
    connect();
    SQLINTEGER floor = 0;
    SQLLEN ind = SQL_NULL_DATA;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g WHERE g > ?", SQL_NTS)));
    bindInt(&floor, &ind);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1);
    EXPECT_EQ(fetchAll(), range(1, 3));
    EXPECT_NE(server.dump().find(":1:NULL"), std::string::npos) << server.dump();
}

/**
 * @brief Dropping the handle with a suspended portal closes the portal before
 * the prepared statement.
 */
TEST_F(PortalExecutionTest, Prepared_DropWhileSuspended_ClosesPortalThenStatement)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 10) g", SQL_NTS)));
    std::string appStmt = cursorName();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    EXPECT_EQ(rowCount(), -1);

    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeHandle(SQL_HANDLE_STMT, stmt)));
    stmt = SQL_NULL_HSTMT;

    // The portal still has rows on the server, so it is closed with
    // Close('P') before the COMMIT: Redshift does not answer a COMMIT while a
    // suspended portal is open.
    int closePortal = server.indexOf("C:P:_rs_portal_");
    int closeStmt = server.indexOf("C:S:" + appStmt);
    int committed = server.indexOf("Q:COMMIT");
    ASSERT_GE(closePortal, 0) << server.dump();
    ASSERT_GE(closeStmt, 0) << server.dump();
    ASSERT_GE(committed, 0) << server.dump();
    EXPECT_LT(closePortal, closeStmt) << "portal must be closed first:\n" << server.dump();
    EXPECT_LT(closePortal, committed) << "portal must be closed before COMMIT:\n" << server.dump();
    EXPECT_EQ(server.count("C:S:" + std::string(OWNED_STMT_PREFIX)), 0) << server.dump();
}

/**
 * @brief A failing Bind on a prepared statement returns an error, closes the
 * portal, rolls back and keeps the application's statement for a retry.
 */
TEST_F(PortalExecutionTest, Prepared_BindFails_KeepsAppStatement)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g /* fail_bind */", SQL_NTS)));
    std::string appStmt = cursorName();
    server.clearEvents();

    EXPECT_EQ(SQLExecute(stmt), SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("bind failed"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("C:P:_rs_portal_"), 1) << server.dump();
    EXPECT_EQ(server.count("C:S:"), 0)
        << "the application's statement must survive a failed execute:\n" << server.dump();
    EXPECT_EQ(server.count("Q:ROLLBACK"), 1) << server.dump();
}

/**
 * @brief A failing Parse on a direct execution returns an error without
 * closing a statement that was never created.
 */
TEST_F(PortalExecutionTest, Direct_ParseFails_NothingToClose)
{
    connect();
    SQLINTEGER floor = 0;
    bindInt(&floor);
    EXPECT_EQ(SQLExecDirect(stmt, (SQLCHAR *)"SELECT g FROM t WHERE fail_parse > ?", SQL_NTS),
              SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("syntax error"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("B:"), 0) << server.dump();
    EXPECT_EQ(server.count("C:"), 0) << server.dump();
    EXPECT_EQ(server.count("Q:ROLLBACK"), 1) << server.dump();
}

/**
 * @brief A failing Execute on a direct execution closes the portal and the
 * driver-owned statement.
 */
TEST_F(PortalExecutionTest, Direct_ExecuteFails_ClosesPortalAndOwnedStatement)
{
    connect();
    SQLINTEGER floor = 0;
    bindInt(&floor);
    EXPECT_EQ(SQLExecDirect(stmt,
                            (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g /* fail_execute */ WHERE g > ?",
                            SQL_NTS),
              SQL_ERROR);
    EXPECT_EQ(server.count("C:P:_rs_portal_"), 1) << server.dump();
    EXPECT_EQ(server.count("C:S:" + std::string(OWNED_STMT_PREFIX)), 1) << server.dump();
}

/**
 * @brief A long SQLSetCursorName name is bound unchanged.
 */
TEST_F(PortalExecutionTest, Prepared_LongCursorName_BoundUnchanged)
{
    connect();
    std::string name(120, 'c');
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetCursorName(stmt, (SQLCHAR *)name.c_str(), SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1);
    EXPECT_EQ(fetchAll(), range(1, 3));
    EXPECT_NE(server.dump().find(":" + name + ":0:"), std::string::npos)
        << "Bind must use the full cursor name:\n" << server.dump();
}

/**
 * @brief Without UseDeclareFetch a prepared statement keeps the old path.
 */
TEST_F(PortalExecutionTest, Prepared_UseDeclareFetchOff_NoPortal)
{
    connect("UseDeclareFetch=0;");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 3));
    EXPECT_EQ(server.count("B:_rs_portal_"), 0) << server.dump();
}

/**
 * @brief A scrollable cursor keeps the old path even with UseDeclareFetch.
 */
TEST_F(PortalExecutionTest, Prepared_ScrollableCursor_NoPortal)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                             (SQLPOINTER)SQL_CURSOR_STATIC, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 3));
    EXPECT_EQ(server.count("B:_rs_portal_"), 0) << server.dump();
}

/**
 * @brief Under autocommit off the portal is closed without a COMMIT.
 */
TEST_F(PortalExecutionTest, Prepared_AutocommitOff_NoCommitOnClose)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1);
    EXPECT_EQ(fetchAll(), range(1, 5));
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();
}

/**
 * @brief Autocommit off: no COMMIT is sent, so the portal is closed with
 * Close('P') before the application's transaction goes on.
 */
TEST_F(PortalExecutionTest, AutocommitOff_CloseSendsClosePortal)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    EXPECT_EQ(server.count("C:P:" + portalNameOf(stmt)), 1) << server.dump();
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();
}

/**
 * @brief Autocommit on: a prepared one-row lookup sends BEGIN, then Bind,
 * Describe and Execute in one request, then COMMIT: three round trips. The
 * COMMIT ends the portal, so no Close('P') is sent.
 */
TEST_F(PortalExecutionTest, AutocommitOn_PreparedLookup_ThreeRoundTrips)
{
    connect();
    SQLINTEGER id = 3;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g WHERE g > ?", SQL_NTS)));
    bindInt(&id);
    id = 2;  // one row: 3
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    std::vector<std::string> ev = server.events();
    ASSERT_EQ(ev.size(), 5u) << server.dump();
    EXPECT_EQ(ev[0], "Q:BEGIN") << server.dump();
    EXPECT_EQ(ev[1].rfind("B:" + portalNameOf(stmt), 0), 0u) << server.dump();
    EXPECT_EQ(ev[2].rfind("D:P:", 0), 0u) << server.dump();
    EXPECT_EQ(ev[3].rfind("E:" + portalNameOf(stmt), 0), 0u) << server.dump();
    EXPECT_EQ(ev[4], "Q:COMMIT") << server.dump();
    EXPECT_EQ(fetchAll(), range(3, 3));
}

/** @brief Text of the error returned when another statement's cursor blocks an execution. */
const char *const BUSY_TEXT = "Connection is busy with an open UseDeclareFetch cursor";

/**
 * @brief Autocommit on: while one statement's cursor still has rows on the
 * server, another statement on the connection is refused. Nothing is closed
 * or read into memory, and the first statement keeps fetching all its rows.
 * Once it is read to the end, the other statement runs.
 */
TEST_F(PortalExecutionTest, AutocommitOn_SiblingWhileRowsLeft_IsRefused)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 10) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));

    server.clearEvents();
    EXPECT_EQ(SQLExecDirect(other, (SQLCHAR *)"SELECT g FROM generate_series(1, 1) g", SQL_NTS),
              SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, other).find(BUSY_TEXT), std::string::npos)
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(server.events().size(), 0u)
        << "a refused execution must send nothing:\n" << server.dump();

    // The first statement is untouched and still fetches in batches. Its
    // last batch closes the cursor and commits its transaction.
    EXPECT_EQ(fetchAll(), range(2, 10));
    EXPECT_GE(server.count("E:" + portalNameOf(stmt)), 4) << server.dump();
    int committed = server.indexOf("Q:COMMIT");
    ASSERT_GE(committed, 0) << server.dump();
    EXPECT_EQ(server.count("C:P:" + portalNameOf(stmt)), 0)
        << "the COMMIT ends the portal:\n" << server.dump();

    // Read to the end: the other statement now runs.
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 1) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_GT(server.indexOf("B:" + portalNameOf(other)), committed) << server.dump();
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief Autocommit on: a cursor that was read to the end but not closed does
 * not block; it is closed and committed before the other statement runs.
 */
TEST_F(PortalExecutionTest, AutocommitOn_SiblingAfterFullRead_Runs)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 4) g", SQL_NTS)));
    EXPECT_EQ(fetchAll(), range(1, 4));

    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    SQLHSTMT saved = stmt;
    stmt = other;
    EXPECT_EQ(fetchAll(), range(1, 3));
    stmt = saved;
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief Autocommit off: while a cursor still has rows on the server, another
 * statement on the connection is refused with HY000, as under autocommit on,
 * and nothing is sent. Redshift does not answer another query next to a
 * suspended compute-node cursor. Once the cursor is read to the end, the
 * other statement runs in the same application transaction.
 */
TEST_F(PortalExecutionTest, AutocommitOff_OtherStatementRefusedWhileRowsLeft)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 7) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));

    server.clearEvents();
    EXPECT_EQ(SQLExecDirect(other, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS),
              SQL_ERROR);
    std::string refusal = diag(SQL_HANDLE_STMT, other);
    EXPECT_NE(refusal.find("HY000"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("Connection is busy"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("another connection"), std::string::npos)
        << "the message must say how to avoid it: " << refusal;
    EXPECT_TRUE(server.events().empty()) << "nothing may be sent:\n" << server.dump();

    EXPECT_EQ(fetchAll(), range(2, 7));
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(server.count("Q:BEGIN"), 0) << "still the application's transaction:\n" << server.dump();
    std::vector<int> second;
    SQLINTEGER v = 0;
    while (SQLFetch(other) == SQL_SUCCESS)
    {
        SQLGetData(other, 1, SQL_C_SLONG, &v, 0, NULL);
        second.push_back(v);
    }
    EXPECT_EQ(second, range(1, 5));
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief SQLPrepare on another handle is refused with HY000 while a cursor
 * has rows left, under autocommit on and off. Nothing is sent: Redshift
 * rejects Parse next to a suspended cursor and aborts the transaction, which
 * would end the cursor. Once the cursor is read to the end, it is allowed.
 */
TEST_F(PortalExecutionTest, SiblingPrepareRefusedWhileRowsLeft)
{
    for (bool autocommitOff : {false, true})
    {
        SCOPED_TRACE(autocommitOff ? "autocommit off" : "autocommit on");
        connect();
        if (autocommitOff)
        {
            ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                        (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
        }
        SQLHSTMT other = SQL_NULL_HSTMT;
        ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
        ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
            stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
        ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
        server.clearEvents();

        EXPECT_EQ(SQLPrepare(other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS),
                  SQL_ERROR);
        EXPECT_NE(diag(SQL_HANDLE_STMT, other).find("Connection is busy"), std::string::npos)
            << diag(SQL_HANDLE_STMT, other);
        EXPECT_EQ(server.count("P:"), 0) << "no Parse may be sent:\n" << server.dump();
        EXPECT_EQ(fetchAll(), range(2, 6)) << "the cursor is not affected";

        EXPECT_TRUE(SQL_SUCCEEDED(SQLPrepare(
            other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)))
            << diag(SQL_HANDLE_STMT, other);
        SQLFreeHandle(SQL_HANDLE_STMT, other);
        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        stmt = SQL_NULL_HSTMT;
        SQLDisconnect(dbc);
    }
}

/**
 * @brief With UseDeclareFetch off nothing changes: no cursors are opened, so
 * a second statement always runs while the first still has rows.
 */
TEST_F(PortalExecutionTest, UseDeclareFetchOff_SiblingNeverRefused)
{
    connect("UseDeclareFetch=0;");
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(fetchAll(), range(2, 5));
    EXPECT_EQ(server.count("B:_rs_portal_"), 0) << server.dump();
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief Autocommit on: SQLEndTran in the middle of a cursor has no effect.
 * The open transaction is the one the driver started for the cursor, not the
 * application's, so no COMMIT is sent and the cursor keeps returning rows.
 */
TEST_F(PortalExecutionTest, AutocommitOn_EndTranMidCursor_NoEffect)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT)));
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();
    EXPECT_EQ(fetchAll(), range(2, 5));
}

/**
 * @brief Autocommit off: SQLEndTran ends the application's transaction, which
 * also ends its cursors; the next fetch reports the error.
 */
TEST_F(PortalExecutionTest, AutocommitOff_EndTranMidCursor_EndsCursor)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT)));
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    EXPECT_EQ(SQLFetch(stmt), SQL_ERROR) << "the cursor ended with the transaction";
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("24000"), std::string::npos)
        << "the next fetch must fail locally with 24000:\n" << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("E:_rs_portal_"), 0)
        << "nothing may be sent for a cursor the commit ended:\n" << server.dump();
}

/**
 * @brief Data-at-execution parameters (SQLParamData / SQLPutData) also go
 * through the portal path and reach Bind.
 */
TEST_F(PortalExecutionTest, Prepared_DataAtExecParam_UsesPortal)
{
    connect();
    SQLLEN ind = SQL_DATA_AT_EXEC;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g WHERE g > ?", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR,
                                               SQL_VARCHAR, 10, 0, (SQLPOINTER)1, 0, &ind)));
    ASSERT_EQ(SQLExecute(stmt), SQL_NEED_DATA) << diag(SQL_HANDLE_STMT, stmt);
    SQLPOINTER token = NULL;
    ASSERT_EQ(SQLParamData(stmt, &token), SQL_NEED_DATA) << diag(SQL_HANDLE_STMT, stmt);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPutData(stmt, (SQLPOINTER) "4", 1))) << diag(SQL_HANDLE_STMT, stmt);
    SQLRETURN rc = SQLParamData(stmt, &token);
    ASSERT_TRUE(SQL_SUCCEEDED(rc)) << diag(SQL_HANDLE_STMT, stmt);

    EXPECT_EQ(rowCount(), -1) << "the portal path was not used";
    EXPECT_EQ(fetchAll(), range(5, 6));
    EXPECT_NE(server.dump().find(":" + cursorName() + ":1:4"), std::string::npos)
        << "Bind must carry the value sent with SQLPutData:\n" << server.dump();
}

/**
 * @brief Autocommit on: a catalog function on another handle is refused like
 * any other execution while a cursor has unread rows, and sends nothing.
 */
TEST_F(PortalExecutionTest, AutocommitOn_SiblingCatalogCallRefused)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    EXPECT_EQ(SQLTables(other, NULL, 0, NULL, 0, (SQLCHAR *)"t", SQL_NTS, NULL, 0), SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, other).find("busy with an open UseDeclareFetch cursor"),
              std::string::npos)
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(SQLColumns(other, NULL, 0, NULL, 0, (SQLCHAR *)"t", SQL_NTS, NULL, 0), SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, other).find("busy with an open UseDeclareFetch cursor"),
              std::string::npos)
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_TRUE(server.events().empty()) << "a refused call must send nothing:\n" << server.dump();
    EXPECT_EQ(fetchAll(), range(2, 6));
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief Autocommit off: SQLEndTran also ends a prepared statement's cursor,
 * the same as an ExecDirect one.
 */
TEST_F(PortalExecutionTest, AutocommitOff_EndTranMidPreparedCursor_EndsCursor)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    SQLINTEGER floor = 0;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g WHERE g > ?", SQL_NTS)));
    bindInt(&floor);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT)));
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    EXPECT_EQ(SQLFetch(stmt), SQL_ERROR) << "the cursor ended with the transaction";

    // The prepared statement itself survives the commit and can run again.
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 5));
}

/**
 * @brief SQLGetInfo reports SQL_CB_PRESERVE with UseDeclareFetch on and off.
 * Driver managers act on SQL_CB_CLOSE by closing every cursor at SQLEndTran,
 * including under autocommit on, where the driver keeps its cursor open on
 * purpose. With autocommit off a commit still ends the server cursor, and the
 * next batch read reports it (AutocommitOff_EndTranMid*Cursor_EndsCursor).
 */
TEST_F(PortalExecutionTest, GetInfo_CursorBehaviorIsPreserve)
{
    for (const char *extra : {"UseDeclareFetch=1;Fetch=2;", "UseDeclareFetch=0;"})
    {
        SCOPED_TRACE(extra);
        connect(extra);
        SQLUSMALLINT commit = 0;
        SQLUSMALLINT rollback = 0;
        ASSERT_TRUE(SQL_SUCCEEDED(SQLGetInfo(dbc, SQL_CURSOR_COMMIT_BEHAVIOR, &commit, sizeof(commit), NULL)));
        ASSERT_TRUE(SQL_SUCCEEDED(SQLGetInfo(dbc, SQL_CURSOR_ROLLBACK_BEHAVIOR, &rollback, sizeof(rollback), NULL)));
        EXPECT_EQ(commit, SQL_CB_PRESERVE);
        EXPECT_EQ(rollback, SQL_CB_PRESERVE);
        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        stmt = SQL_NULL_HSTMT;
        SQLDisconnect(dbc);
    }
}

/**
 * @brief Turning autocommit on while a cursor is open commits the
 * application's transaction, which ends the cursor. The connection is usable
 * afterwards.
 */
TEST_F(PortalExecutionTest, AutocommitOffToOn_MidCursor_CommitsAndEndsCursor)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0)));
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();

    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2)) << "only the rows already read arrive";
    EXPECT_EQ(last, SQL_ERROR) << "the cursor ended with the commit";

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 3));
}

/**
 * @brief Turning autocommit off while a cursor is open hands its transaction
 * to the application: nothing is committed, another statement is still
 * refused while the cursor has rows left, closing the cursor commits
 * nothing, and SQLEndTran ends it.
 */
TEST_F(PortalExecutionTest, AutocommitOnToOff_MidCursor_CursorJoinsApplicationTransaction)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();

    EXPECT_EQ(SQLExecDirect(other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS),
              SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, other).find("Connection is busy"), std::string::npos)
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(fetchAll(), range(2, 6));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << "the transaction is the application's:\n"
                                           << server.dump();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT)));
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief The query timeout is set on the server before the cursor opens, and
 * a timeout on a later batch reports the error. The driver ends its
 * transaction, so the connection is usable afterwards.
 */
TEST_F(PortalExecutionTest, QueryTimeout_LaterBatchTimesOut_ReportsErrorThenRecovers)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_QUERY_TIMEOUT, (SQLPOINTER)7, 0)));
    SQLINTEGER floor = 0;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt,
        (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g WHERE g > ? /* timeout_later_batch */",
        SQL_NTS)));
    bindInt(&floor);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    int timeoutAt = server.indexOf("Q:set statement_timeout to 7000");
    EXPECT_GE(timeoutAt, 0) << server.dump();
    EXPECT_LT(timeoutAt, server.indexOf("B:_rs_portal_")) << server.dump();

    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(1, 2)) << "only the first batch arrives";
    EXPECT_EQ(last, SQL_ERROR) << server.dump();
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("statement timeout"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 3));
}

/** @brief SQLPrepareW and SQLExecDirectW take the same portal path. */
TEST_F(PortalExecutionTest, WideFunctions_UsePortal)
{
    connect();
    SQLINTEGER floor = 3;
    std::vector<SQLWCHAR> prepared = wide("SELECT g FROM generate_series(1, 6) g WHERE g > ?");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepareW(stmt, prepared.data(), SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    bindInt(&floor);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1) << "the portal path was not used";
    EXPECT_EQ(fetchAll(), range(4, 6));
    EXPECT_EQ(server.count("B:_rs_portal_"), 1) << server.dump();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_RESET_PARAMS)));
    server.clearEvents();
    std::vector<SQLWCHAR> direct = wide("SELECT g FROM generate_series(1, 5) g");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirectW(stmt, direct.data(), SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1) << "the portal path was not used";
    EXPECT_EQ(fetchAll(), range(1, 5));
    EXPECT_EQ(server.count("B:_rs_portal_"), 1) << server.dump();
}

/**
 * @brief Autocommit on: reaching SQL_ATTR_MAX_ROWS ends the cursor, so it no
 * longer blocks the connection. Covers the limit falling on a batch boundary
 * (2) and inside a batch (3).
 */
TEST_F(PortalExecutionTest, AutocommitOn_MaxRowsEndsCursor_OtherStatementRuns)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    for (int maxRows : {2, 3})
    {
        ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_MAX_ROWS,
                                                 (SQLPOINTER)(intptr_t)maxRows, 0)));
        ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
            stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 10) g", SQL_NTS)));
        server.clearEvents();
        EXPECT_EQ(fetchAll(), range(1, maxRows));
        EXPECT_EQ(server.count("Q:COMMIT"), 1) << maxRows << ":\n" << server.dump();

        ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
            other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)))
            << maxRows << ": " << diag(SQL_HANDLE_STMT, other);
        ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(other, SQL_CLOSE)));
        ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    }
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief Autocommit on: SQLMoreResults moves past the cursor's only result,
 * which ends it, so it no longer blocks the connection.
 */
TEST_F(PortalExecutionTest, AutocommitOn_MoreResultsEndsCursor_OtherStatementRuns)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 10) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    EXPECT_EQ(SQLMoreResults(stmt), SQL_NO_DATA);
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief SQLCancel while the application is between batches: no more batches
 * are read, the next one fails with HY008, the cursor ends and the
 * connection is free for other statements.
 */
TEST_F(PortalExecutionTest, Cancel_BetweenBatches_NextBatchFailsAndCursorEnds)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    ASSERT_EQ(SQLCancel(stmt), SQL_SUCCESS) << diag(SQL_HANDLE_STMT, stmt);
    // SQLCancel itself closes the cursor and commits: the other statement runs
    // right away, before anything is fetched on the cancelled one (under
    // unixODBC the driver manager answers that fetch itself).
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << "SQLCancel must end the cursor transaction:\n"
                                           << server.dump();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);

    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2)) << "only the rows already read arrive";
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("HY008"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("E:" + portalNameOf(stmt)), 0) << "no batch is read after the cancel:\n"
                                                          << server.dump();
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief Autocommit off: SQLCancel on a cursor between batches returns at
 * once, also while another statement holds the connection lock for its
 * query. The cursor stops at its next batch read: the rows in memory arrive,
 * then HY008, and nothing more is read from the server.
 */
TEST_F(PortalExecutionTest, AutocommitOff_CancelBetweenBatches_DoesNotWaitForLock)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    RS_CONN_INFO *pConn = ((RS_STMT_INFO *)stmt)->phdbc;
    server.clearEvents();

    // Another statement's query holds the lock.
    rsLockSem(pConn->hSemMultiStmt);
    std::atomic<bool> done(false);
    std::atomic<int> rc(-99);
    std::thread canceller([&]() {
        rc = SQLCancel(stmt);
        done = true;
    });
    for (int i = 0; i < 200 && !done; i++)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    bool returnedWhileLocked = done.load();
    rsUnlockSem(pConn->hSemMultiStmt);
    canceller.join();
    EXPECT_TRUE(returnedWhileLocked) << "SQLCancel must not wait for the connection lock";
    EXPECT_EQ(rc.load(), SQL_SUCCESS);

    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2));
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("HY008"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("E:" + portalNameOf(stmt)), 0) << server.dump();
    EXPECT_FALSE(((RS_STMT_INFO *)stmt)->iPortalActive);
}

/**
 * @brief Runs work on another thread while this thread holds a lock: the work
 * must stay blocked while the lock is held and complete after it is released.
 */
static void expectBlockedByLock(const std::function<void()> &lock, const std::function<void()> &unlock,
                                const std::function<void()> &work, const char *what)
{
    lock();
    std::atomic<bool> done(false);
    std::thread worker([&]() {
        work();
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(done.load()) << what << " must wait for the lock";
    unlock();
    worker.join();
    EXPECT_TRUE(done.load()) << what;
}

/**
 * @brief SQLEndTran, SQL_ATTR_TXN_ISOLATION, SQLCancel and SQLFreeHandle on a
 * connection with open cursors wait for the lock that protects what they
 * read and change: the connection lock (hSemMultiStmt) or the statement list
 * mutex. Removing one of those locks makes this test fail.
 */
TEST_F(PortalExecutionTest, PortalPaths_WaitForTheirLocks)
{
    connect();
    RS_CONN_INFO *pConn = ((RS_STMT_INFO *)stmt)->phdbc;
    auto lockSem = [&]() { rsLockSem(pConn->hSemMultiStmt); };
    auto unlockSem = [&]() { rsUnlockSem(pConn->hSemMultiStmt); };
    auto lockList = [&]() { rsLockMutex(pConn->hStmtListMutex); };
    auto unlockList = [&]() { rsUnlockMutex(pConn->hStmtListMutex); };

    // Autocommit on, cursor with rows left.
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    expectBlockedByLock(lockList, unlockList, [&]() {
        SQLSetConnectAttr(dbc, SQL_ATTR_TXN_ISOLATION, (SQLPOINTER)SQL_TXN_SERIALIZABLE, 0);
    }, "SQL_ATTR_TXN_ISOLATION");
    expectBlockedByLock(lockSem, unlockSem, [&]() { SQLCancel(stmt); }, "SQLCancel (autocommit on)");
    EXPECT_FALSE(((RS_STMT_INFO *)stmt)->iPortalActive);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));

    // Autocommit off, cursor in the application's transaction.
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    expectBlockedByLock(lockSem, unlockSem, [&]() { SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT); },
                        "SQLEndTran");

    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    expectBlockedByLock(lockList, unlockList, [&]() { SQLFreeHandle(SQL_HANDLE_STMT, other); },
                        "SQLFreeHandle");
}

/**
 * @brief The cancel of a closed cursor does not leak into the next execution
 * on the same handle: a scrollable (non-portal) query reads to the end with no
 * HY008.
 */
TEST_F(PortalExecutionTest, Cancel_BetweenBatches_NextNonPortalExecutionNotAffected)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    ASSERT_EQ(SQLCancel(stmt), SQL_SUCCESS) << diag(SQL_HANDLE_STMT, stmt);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));

    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_CURSOR_TYPE,
                                             (SQLPOINTER)SQL_CURSOR_STATIC, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(1, 3));
    EXPECT_EQ(last, SQL_NO_DATA) << diag(SQL_HANDLE_STMT, stmt);
}

/**
 * @brief SQLCancel on a cursor whose rows are all read does nothing (ODBC 3):
 * there is nothing left to stop.
 */
TEST_F(PortalExecutionTest, Cancel_AfterLastBatch_NoEffect)
{
    connect();
    // Fetch=2 and 3 rows: the second batch has 1 row, fewer than the limit, so
    // it completes the portal, which is closed with it.
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)));
    EXPECT_EQ(fetchAll(), range(1, 3));
    ASSERT_FALSE(((RS_STMT_INFO *)stmt)->iPortalActive);
    ASSERT_EQ(SQLCancel(stmt), SQL_SUCCESS);
    EXPECT_EQ(SQLFetch(stmt), SQL_NO_DATA);
}

/**
 * @brief A batch that exactly fills the Fetch size is reported as suspended,
 * as by Redshift, even when it held the last row. The driver cannot tell the
 * result has ended until it asks for one more batch, so SQLCancel then stops
 * the cursor: the rows in memory arrive, then HY008. Reading on instead ends
 * with SQL_NO_DATA after one empty batch.
 */
TEST_F(PortalExecutionTest, ExactFetchSizeBatch_StaysSuspendedUntilNextBatch)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    EXPECT_TRUE(((RS_STMT_INFO *)stmt)->iPortalSuspended);
    ASSERT_EQ(SQLCancel(stmt), SQL_SUCCESS);
    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2));
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("HY008"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)));
    server.clearEvents();
    EXPECT_EQ(fetchAll(), range(1, 2));
    EXPECT_EQ(server.count("E:" + portalNameOf(stmt)), 1)
        << "one more batch tells the driver the result ended:\n" << server.dump();
    EXPECT_FALSE(((RS_STMT_INFO *)stmt)->iPortalActive);
}

/**
 * @brief SQLRowCount stays -1 for a result read through a portal, also after
 * the driver closes the portal early: when SQL_ATTR_MAX_ROWS is reached,
 * after SQLCancel, and after another statement closes a fully read cursor.
 * Only one batch is ever in memory, so the batch size is not the total.
 */
TEST_F(PortalExecutionTest, RowCount_StaysUnknownAfterPortalCloses)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);

    // SQL_ATTR_MAX_ROWS inside the second batch.
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_MAX_ROWS, (SQLPOINTER)3, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 10) g", SQL_NTS)));
    EXPECT_EQ(fetchAll(), range(1, 3));
    EXPECT_EQ(rowCount(), -1) << "after SQL_ATTR_MAX_ROWS closed the portal";
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_MAX_ROWS, (SQLPOINTER)0, 0)));

    // SQLCancel between batches.
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    ASSERT_EQ(SQLCancel(stmt), SQL_SUCCESS);
    SQLRETURN last = SQL_SUCCESS;
    fetchUntilEnd(&last);
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_EQ(rowCount(), -1) << "after SQLCancel closed the portal";
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));

    // Fully read, then closed by another statement's execution.
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    EXPECT_EQ(fetchAll(), range(1, 5));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(rowCount(), -1) << "after another statement closed the portal";
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/** @brief With UseDeclareFetch off, SQLRowCount still gives the SELECT's total. */
TEST_F(PortalExecutionTest, RowCount_UseDeclareFetchOff_GivesTotal)
{
    connect("UseDeclareFetch=0;");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    EXPECT_EQ(rowCount(), 5);
    EXPECT_EQ(fetchAll(), range(1, 5));
    EXPECT_EQ(rowCount(), 5);
}

/**
 * @brief A close that waited for the connection lock sees the portal already
 * closed by the thread that held the lock, and sends nothing.
 *
 * Before the fix, libpqPortalClose read "portal open" before it took the lock,
 * so it waited, then sent Close and COMMIT a second time for a portal that no
 * longer existed.
 */
TEST_F(PortalExecutionTest, PortalFetch_WaitingForLock_SeesPortalClosed)
{
    connect("UseDeclareFetch=1;Fetch=2;FetchRefCursor=0;");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)stmt;
    RS_CONN_INFO *pConn = pStmt->phdbc;
    ASSERT_TRUE(pStmt->iPortalSuspended);
    server.clearEvents();

    // This thread holds the lock, so the other thread's batch read waits.
    rsLockSem(pConn->hSemMultiStmt);
    std::atomic<bool> started(false);
    std::atomic<long> fetched(-2);
    std::thread reader([&]() {
        started = true;
        fetched = libpqPortalFetchNextBatch(pStmt);
    });
    while (!started)
    {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the reader is now waiting

    // Close the cursor while the reader waits, then let it go.
    libpqPortalClose(pStmt, FALSE);
    rsUnlockSem(pConn->hSemMultiStmt);
    reader.join();

    EXPECT_EQ(fetched.load(), 0) << "a closed cursor has no next batch";
    EXPECT_EQ(server.count("E:"), 0)
        << "nothing may be resumed for a closed portal:\n" << server.dump();
}

/**
 * @brief SQLCancel closes the cursor while a batch read waits for the
 * connection lock. The read reports HY008, not the end of the result, so the
 * application cannot take a cancelled read for a complete one.
 */
TEST_F(PortalExecutionTest, PortalFetch_CancelledWhileWaitingForLock_ReportsHY008)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)stmt;
    RS_CONN_INFO *pConn = pStmt->phdbc;
    ASSERT_TRUE(pStmt->iPortalSuspended);

    rsLockSem(pConn->hSemMultiStmt);
    std::atomic<bool> started(false);
    std::atomic<long> fetched(-2);
    std::thread reader([&]() {
        started = true;
        fetched = libpqPortalFetchNextBatch(pStmt);
    });
    while (!started)
    {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the reader is now waiting

    // What SQLCancel does when no batch is being read (libpqCancelPortal).
    libpqPortalClose(pStmt, FALSE);
    pStmt->iPortalCancelRequested = 1;
    rsUnlockSem(pConn->hSemMultiStmt);
    reader.join();

    EXPECT_EQ(fetched.load(), -1) << "a cancelled cursor must not look fully read";
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("HY008"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_FALSE(pStmt->iPortalCancelRequested);
}

/**
 * @brief SQLDisconnect's reset of the cursor flags waits for the connection
 * lock, so an execution still running on another thread cannot set them again
 * after the reset.
 */
TEST_F(PortalExecutionTest, ResetPortalsOnDisconnect_WaitsForConnectionLock)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)stmt;
    RS_CONN_INFO *pConn = pStmt->phdbc;

    rsLockSem(pConn->hSemMultiStmt);
    std::atomic<bool> done(false);
    std::thread resetter([&]() {
        libpqResetPortalsOnDisconnect(pConn);
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(done.load()) << "the reset must wait for the connection lock";
    EXPECT_TRUE(pStmt->iPortalActive);
    rsUnlockSem(pConn->hSemMultiStmt);
    resetter.join();
    EXPECT_TRUE(done.load());
    EXPECT_FALSE(pStmt->iPortalActive);
}

TEST_F(PortalExecutionTest, PortalClose_WaitingForLock_SeesPortalClosed)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)stmt;
    RS_CONN_INFO *pConn = pStmt->phdbc;
    ASSERT_TRUE(pStmt->iPortalActive);
    server.clearEvents();

    // This thread holds the lock, so the other thread's close has to wait.
    rsLockSem(pConn->hSemMultiStmt);
    std::atomic<bool> started(false);
    std::thread closer([&]() {
        started = true;
        libpqPortalClose(pStmt, TRUE);
    });
    while (!started)
    {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the closer is now waiting

    // Close the portal while the other thread waits, then let it go.
    libpqPortalClose(pStmt, FALSE);
    rsUnlockSem(pConn->hSemMultiStmt);
    closer.join();

    EXPECT_EQ(server.count("C:P:_rs_portal_"), 1) << "the portal must be closed once:\n" << server.dump();
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    EXPECT_FALSE(pStmt->iPortalActive);
    EXPECT_FALSE(pStmt->iPortalSuspended);
}

/**
 * @brief Statements allocated and freed on one thread while another thread
 * runs UseDeclareFetch queries on the same connection.
 *
 * Each execution walks the connection's statement list to check the other
 * statements' cursors. Freeing a statement removes it from that list and
 * deletes it. The list mutex makes the free wait for a walk in progress; this
 * test drives both paths at the same time and checks every result.
 */
TEST_F(PortalExecutionTest, FreeStatementsWhileAnotherThreadExecutes)
{
    connect();
    std::atomic<bool> stop(false);
    std::atomic<int> freed(0);
    std::thread churn([&]() {
        while (!stop)
        {
            SQLHSTMT tmp = SQL_NULL_HSTMT;
            if (SQLAllocHandle(SQL_HANDLE_STMT, dbc, &tmp) == SQL_SUCCESS)
            {
                SQLFreeHandle(SQL_HANDLE_STMT, tmp);
                freed++;
            }
        }
    });
    // EXPECT and break instead of ASSERT: returning before the join would
    // destroy a joinable thread and end the whole test binary.
    for (int i = 0; i < 300; i++)
    {
        bool ran = SQL_SUCCEEDED(SQLExecDirect(
            stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS));
        EXPECT_TRUE(ran) << "run " << i << ": " << diag(SQL_HANDLE_STMT, stmt);
        if (!ran)
        {
            break;
        }
        std::vector<int> rows = fetchAll();
        EXPECT_EQ(rows, range(1, 3)) << "run " << i;
        bool closed = SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE));
        EXPECT_TRUE(closed) << "run " << i;
        if (rows != range(1, 3) || !closed)
        {
            break;
        }
    }
    stop = true;
    churn.join();
    EXPECT_GT(freed.load(), 0) << "the other thread never freed a statement";
}

/**
 * @brief Runs a portal execution that fails inside the application's own
 * transaction (autocommit off, TransactionErrorBehavior=0) and checks that the
 * driver does not roll that transaction back.
 *
 * A change that always rolled back after a failed portal run would throw away
 * the UPDATE sent first, so the test counts the ROLLBACK and BEGIN the driver
 * sends.
 *
 * @param failingSql SQL text that makes the fake server fail one protocol step
 * @param prepared   TRUE to run it as SQLPrepare + SQLExecute, FALSE as SQLExecDirect
 */
#define EXPECT_FAILED_RUN_KEEPS_APP_TRANSACTION(failingSql, prepared)                           \
    do                                                                                          \
    {                                                                                           \
        connect("UseDeclareFetch=1;Fetch=2;FetchRefCursor=0;TransactionErrorBehavior=0;");     \
        ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,                   \
                                                    (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));       \
        ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(stmt, (SQLCHAR *)"UPDATE t SET x = 1", SQL_NTS))) \
            << diag(SQL_HANDLE_STMT, stmt);                                                     \
        ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));                               \
        server.clearEvents();                                                                   \
        SQLRETURN failedRc;                                                                     \
        if (prepared)                                                                           \
        {                                                                                       \
            ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(stmt, (SQLCHAR *)(failingSql), SQL_NTS)));     \
            failedRc = SQLExecute(stmt);                                                        \
        }                                                                                       \
        else                                                                                    \
        {                                                                                       \
            failedRc = SQLExecDirect(stmt, (SQLCHAR *)(failingSql), SQL_NTS);                   \
        }                                                                                       \
        EXPECT_EQ(failedRc, SQL_ERROR) << server.dump();                                        \
        EXPECT_EQ(server.count("Q:ROLLBACK"), 0)                                                \
            << "a failed portal run must leave the application's transaction alone:\n"          \
            << server.dump();                                                                   \
        EXPECT_EQ(server.count("Q:BEGIN"), 0) << server.dump();                                 \
    } while (0)

/** @brief A failing Bind inside the application's transaction sends no ROLLBACK. */
TEST_F(PortalExecutionTest, AutocommitOff_PreparedBindFails_NoRollback)
{
    EXPECT_FAILED_RUN_KEEPS_APP_TRANSACTION("SELECT g FROM generate_series(1, 3) g /* fail_bind */", true);
}

/** @brief A failing Parse inside the application's transaction sends no ROLLBACK. */
TEST_F(PortalExecutionTest, AutocommitOff_DirectParseFails_NoRollback)
{
    EXPECT_FAILED_RUN_KEEPS_APP_TRANSACTION("SELECT g FROM generate_series(1, 3) g /* fail_parse */", false);
}

/** @brief A failing Execute inside the application's transaction sends no ROLLBACK. */
TEST_F(PortalExecutionTest, AutocommitOff_DirectExecuteFails_NoRollback)
{
    EXPECT_FAILED_RUN_KEEPS_APP_TRANSACTION("SELECT g FROM generate_series(1, 3) g /* fail_execute */", false);
}

/**
 * @brief SQLSetCursorName after SQLPrepare must not change which server
 * statement SQLExecute binds or SQL_DROP closes.
 */
TEST_F(PortalExecutionTest, Prepared_CursorRenamedAfterPrepare_BindsAndDropsPreparedName)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 4) g", SQL_NTS)));
    std::string prepared = cursorName();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetCursorName(stmt, (SQLCHAR *)"renamed_cursor", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    ASSERT_EQ(cursorName(), "renamed_cursor");

    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1) << "the portal path was not used";
    EXPECT_EQ(fetchAll(), range(1, 4));
    EXPECT_NE(server.dump().find(":" + prepared + ":0:"), std::string::npos)
        << "Bind must name the statement SQLPrepare created:\n" << server.dump();
    EXPECT_EQ(server.count("B:_rs_portal_:renamed_cursor"), 0) << server.dump();

    server.clearEvents();
    SQLHSTMT dropped = stmt;
    stmt = SQL_NULL_HSTMT;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeHandle(SQL_HANDLE_STMT, dropped)));
    EXPECT_EQ(server.count("C:S:" + prepared), 1)
        << "SQL_DROP must close the statement SQLPrepare created:\n" << server.dump();
    EXPECT_EQ(server.count("C:S:renamed_cursor"), 0) << server.dump();
}

/**
 * @brief A later batch sends no SET statement_timeout, also when the
 * statement's query timeout changed after SQLExecute. Redshift does not
 * answer a simple query next to the cursor's own suspended portal.
 */
TEST_F(PortalExecutionTest, QueryTimeoutChangedMidCursor_NoSetBeforeLaterBatch)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_QUERY_TIMEOUT, (SQLPOINTER)7, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_GE(server.indexOf("Q:set statement_timeout to 7000"), 0) << server.dump();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_QUERY_TIMEOUT, (SQLPOINTER)9, 0)));
    server.clearEvents();

    EXPECT_EQ(fetchAll(), range(2, 6));
    EXPECT_EQ(server.count("Q:set statement_timeout"), 0) << server.dump();
    // The only simple query is the driver's COMMIT after the last batch.
    std::vector<std::string> events = server.events();
    int lastExecute = -1, firstQuery = -1;
    for (int i = 0; i < (int)events.size(); i++)
    {
        if (events[i].rfind("E:", 0) == 0)
        {
            lastExecute = i;
        }
        if (firstQuery < 0 && events[i].rfind("Q:", 0) == 0)
        {
            firstQuery = i;
        }
    }
    EXPECT_TRUE(firstQuery < 0 || firstQuery > lastExecute)
        << "no simple query between batches:" << "\n" << server.dump();
}

/**
 * @brief SQLDisconnect with a statement still mid-cursor must not leave the
 * statement's cursor flags behind: after SQLConnect on the same handle, other
 * statements run.
 */
TEST_F(PortalExecutionTest, Disconnect_MidCursor_ReconnectedConnectionIsNotBusy)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    SQLHSTMT left = stmt;
    stmt = SQL_NULL_HSTMT;

    ASSERT_TRUE(SQL_SUCCEEDED(SQLDisconnect(dbc)));
    connect();  // same connection handle, new socket, new statement

    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 3));
    SQLFreeHandle(SQL_HANDLE_STMT, left);
}

/**
 * @brief SQL_DIAG_CURSOR_ROW_COUNT is unknown (-1) for a result read through a
 * portal, like SQLRowCount.
 */
TEST_F(PortalExecutionTest, DiagCursorRowCount_UnknownWithPortal)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 10) g", SQL_NTS)));
    SQLLEN count = 0;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 0, SQL_DIAG_CURSOR_ROW_COUNT,
                                              &count, 0, NULL)));
    EXPECT_EQ(count, -1);
    EXPECT_EQ(rowCount(), -1);
}

/**
 * @brief The driver promises an exact cursor row count (SQL_CA2_CRC_EXACT)
 * only when UseDeclareFetch is off.
 */
TEST_F(PortalExecutionTest, GetInfo_CrcExactOnlyWithoutUseDeclareFetch)
{
    for (bool declareFetch : {true, false})
    {
        SCOPED_TRACE(declareFetch ? "UseDeclareFetch=1" : "UseDeclareFetch=0");
        connect(declareFetch ? "UseDeclareFetch=1;Fetch=2;" : "UseDeclareFetch=0;");
        SQLUINTEGER attrs = 0;
        ASSERT_TRUE(SQL_SUCCEEDED(SQLGetInfo(dbc, SQL_FORWARD_ONLY_CURSOR_ATTRIBUTES2, &attrs,
                                             sizeof(attrs), NULL)));
        EXPECT_EQ((attrs & SQL_CA2_CRC_EXACT) != 0, !declareFetch);
        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        stmt = SQL_NULL_HSTMT;
        SQLDisconnect(dbc);
    }
}

/**
 * @brief SQL_ATTR_TXN_ISOLATION under autocommit on is not blocked by the
 * transaction the driver itself started for a cursor. Redshift supports only
 * SERIALIZABLE, which is already the setting, so the call changes nothing and
 * the cursor keeps reading: SERIALIZABLE succeeds, READ_COMMITTED (what a
 * connection pool sets on reset) returns 01S02. Nothing is sent to the server.
 */
TEST_F(PortalExecutionTest, AutocommitOn_TxnIsolation_NotBlockedByDriverTransaction)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    EXPECT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_TXN_ISOLATION, (SQLPOINTER)SQL_TXN_SERIALIZABLE, 0),
              SQL_SUCCESS)
        << diag(SQL_HANDLE_DBC, dbc);
    EXPECT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_TXN_ISOLATION, (SQLPOINTER)SQL_TXN_READ_COMMITTED, 0),
              SQL_SUCCESS_WITH_INFO);
    EXPECT_NE(diag(SQL_HANDLE_DBC, dbc).find("01S02"), std::string::npos)
        << diag(SQL_HANDLE_DBC, dbc);
    EXPECT_EQ(server.count("C:P:"), 0) << "the cursor must stay open:\n" << server.dump();
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();
    EXPECT_EQ(fetchAll(), range(2, 6));
}

/**
 * @brief Autocommit off, the application's own transaction is open: changing
 * SQL_ATTR_TXN_ISOLATION is refused with HY011 before the value is checked,
 * the same SQLSTATE as before (also for an invalid value), and the cursor in
 * that transaction is left open.
 */
TEST_F(PortalExecutionTest, AutocommitOff_TxnIsolationInAppTransaction_HY011)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    for (SQLULEN value : {(SQLULEN)SQL_TXN_SERIALIZABLE, (SQLULEN)12345})
    {
        EXPECT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_TXN_ISOLATION, (SQLPOINTER)value, 0), SQL_ERROR);
        EXPECT_NE(diag(SQL_HANDLE_DBC, dbc).find("HY011"), std::string::npos)
            << value << ": " << diag(SQL_HANDLE_DBC, dbc);
    }
    EXPECT_EQ(server.count("C:P:"), 0) << server.dump();
    EXPECT_EQ(fetchAll(), range(2, 6));
}

/**
 * @brief An invalid SQL_ATTR_TXN_ISOLATION value is rejected with HY024
 * before anything changes: the cursor and its transaction are left as they
 * were.
 */
TEST_F(PortalExecutionTest, AutocommitOn_TxnIsolationInvalidValue_LeavesCursorOpen)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    EXPECT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_TXN_ISOLATION, (SQLPOINTER)12345, 0), SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_DBC, dbc).find("HY024"), std::string::npos)
        << diag(SQL_HANDLE_DBC, dbc);
    EXPECT_EQ(server.count("C:P:"), 0) << server.dump();
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();
    EXPECT_EQ(fetchAll(), range(2, 6));
}

/**
 * @brief A COMMIT the server rejects makes SQLEndTran return SQL_ERROR.
 */
TEST_F(PortalExecutionTest, AutocommitOff_EndTranCommitRejected_ReturnsError)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));

    server.rejectCommit(true);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT), SQL_ERROR)
        << "a failed COMMIT must not look like a success:\n" << server.dump();
    EXPECT_NE(diag(SQL_HANDLE_DBC, dbc).find("commit rejected"), std::string::npos)
        << diag(SQL_HANDLE_DBC, dbc);
    server.rejectCommit(false);
}

/**
 * @brief Setting autocommit on while it is already on, in the middle of a
 * cursor, does not adopt or end the cursor: the driver commits once, when the
 * cursor closes.
 */
TEST_F(PortalExecutionTest, AutocommitOnToOn_MidCursor_DoesNotAdoptCursor)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0)));
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();
    EXPECT_EQ(fetchAll(), range(2, 5)) << "the cursor must keep returning rows";

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << "one COMMIT, when the cursor closes:\n" << server.dump();
}

/**
 * @brief SQLCancel on one thread stops a batch that SQLFetch is waiting for on
 * another thread. The cancel reaches the server on its own connection, the
 * fetch fails with HY008 (not the server's 57014), and the connection is free
 * for another statement afterwards.
 */
TEST_F(PortalExecutionTest, Cancel_DuringBatchRead_StopsFetchWithHY008)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g /* block_next_batch */", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);

    std::vector<int> fetched;
    SQLRETURN last = SQL_SUCCESS;
    std::thread fetcher([&]() { fetched = fetchUntilEnd(&last); });

    // Wait until the fetcher's read of batch 2 is waiting on the server.
    for (int waited = 0; waited < 500 && server.count("E:_rs_portal_") < 2; waited++)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // EXPECT, not ASSERT, before the join: returning first would destroy a
    // joinable thread. The cancel is sent either way, so the fetcher ends.
    EXPECT_GE(server.count("E:_rs_portal_"), 2) << server.dump();
    EXPECT_EQ(SQLCancel(stmt), SQL_SUCCESS);
    fetcher.join();

    EXPECT_EQ(fetched, range(1, 2)) << "only the first batch arrives";
    EXPECT_EQ(last, SQL_ERROR);
    std::string error = diag(SQL_HANDLE_STMT, stmt);
    EXPECT_NE(error.find("HY008"), std::string::npos) << error;
    EXPECT_EQ(error.find("57014"), std::string::npos) << "the server's error must be replaced:\n" << error;
    EXPECT_EQ(server.count("CANCEL"), 1) << "the cancel must reach the server:\n" << server.dump();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief SQLCancel overlaps a batch that fails for another reason: the fetch
 * reports that failure, not HY008, so a real error is not hidden as a cancel.
 */
TEST_F(PortalExecutionTest, Cancel_DuringBatchRead_OtherFailureKeepsItsError)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g /* block_next_batch_other_error */",
        SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);

    std::vector<int> fetched;
    SQLRETURN last = SQL_SUCCESS;
    std::thread fetcher([&]() { fetched = fetchUntilEnd(&last); });
    for (int waited = 0; waited < 500 && server.count("E:_rs_portal_") < 2; waited++)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_GE(server.count("E:_rs_portal_"), 2) << server.dump();
    EXPECT_EQ(SQLCancel(stmt), SQL_SUCCESS);
    fetcher.join();

    EXPECT_EQ(fetched, range(1, 2));
    EXPECT_EQ(last, SQL_ERROR);
    std::string error = diag(SQL_HANDLE_STMT, stmt);
    EXPECT_NE(error.find("internal error during batch"), std::string::npos) << error;
    EXPECT_EQ(error.find("HY008"), std::string::npos) << "only a 57014 means the cancel:\n" << error;
}

/**
 * @brief Autocommit off: a COMMIT sent as SQL text on another handle is
 * refused like any other statement while a cursor has rows left. Nothing is
 * sent and the cursor reads on.
 */
TEST_F(PortalExecutionTest, AutocommitOff_SqlTextCommitRefusedWhileRowsLeft)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    EXPECT_EQ(SQLExecDirect(other, (SQLCHAR *)"COMMIT", SQL_NTS), SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, other).find("Connection is busy"), std::string::npos)
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(server.count("Q:"), 0) << server.dump();
    EXPECT_EQ(fetchAll(), range(2, 6));
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief Autocommit off: after the cursor is read to the end, a COMMIT sent as
 * SQL text on another handle runs and ends the transaction; the next
 * statement starts a new one.
 */
TEST_F(PortalExecutionTest, AutocommitOff_SqlTextCommitAfterFullRead_EndsTransaction)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)));
    EXPECT_EQ(fetchAll(), range(1, 3));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(other, (SQLCHAR *)"COMMIT", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(other, SQL_CLOSE)));
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 2) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, other);
    EXPECT_EQ(server.count("Q:BEGIN"), 1) << "a new transaction starts:\n" << server.dump();
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief A failed COMMIT that leaves the transaction open: a cursor with rows
 * left on the server was already closed before the COMMIT was sent (Redshift
 * refuses a COMMIT next to a suspended portal), so it stays ended. The
 * transaction is still open and a ROLLBACK ends it.
 */
TEST_F(PortalExecutionTest, AutocommitOff_CommitFailsTransactionStaysOpen_SuspendedCursorAlreadyClosed)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    server.rejectCommitKeepTransaction(true);
    EXPECT_EQ(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT), SQL_ERROR) << server.dump();
    server.rejectCommitKeepTransaction(false);
    EXPECT_EQ(server.count("C:P:" + portalNameOf(stmt)), 1)
        << "the suspended cursor is closed before the COMMIT:\n" << server.dump();
    EXPECT_FALSE(((RS_STMT_INFO *)stmt)->iPortalActive);

    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK))) << server.dump();
    EXPECT_EQ(server.count("Q:ROLLBACK"), 1) << "the transaction was still open:\n" << server.dump();
    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2));
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("24000"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
}

/**
 * @brief Autocommit off: SQLEndTran(SQL_COMMIT) with rows left on the server
 * closes the cursor with Close('P') before the COMMIT. Redshift answers a
 * COMMIT sent next to a suspended portal with an error and no ReadyForQuery,
 * so the order matters. The rows in memory are still read, then 24000.
 */
TEST_F(PortalExecutionTest, AutocommitOff_EndTranCommitWithRowsLeft_ClosesPortalBeforeCommit)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    ASSERT_TRUE(((RS_STMT_INFO *)stmt)->iPortalSuspended);
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT))) << server.dump();
    int closed = server.indexOf("C:P:" + portalNameOf(stmt));
    int committed = server.indexOf("Q:COMMIT");
    ASSERT_GE(closed, 0) << server.dump();
    ASSERT_GE(committed, 0) << server.dump();
    EXPECT_LT(closed, committed) << "the cursor must be closed before the COMMIT:\n" << server.dump();

    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2)) << "the rows already in memory still arrive";
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("24000"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("E:" + portalNameOf(stmt)), 0) << server.dump();
}

/**
 * @brief Autocommit off: SQLEndTran(SQL_ROLLBACK) with rows left closes the
 * cursor before the ROLLBACK, like a COMMIT.
 */
TEST_F(PortalExecutionTest, AutocommitOff_EndTranRollbackWithRowsLeft_ClosesPortalBeforeRollback)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK))) << server.dump();
    int closed = server.indexOf("C:P:" + portalNameOf(stmt));
    int rolledBack = server.indexOf("Q:ROLLBACK");
    ASSERT_GE(closed, 0) << server.dump();
    ASSERT_GE(rolledBack, 0) << server.dump();
    EXPECT_LT(closed, rolledBack) << server.dump();
    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2));
    EXPECT_EQ(last, SQL_ERROR);
}

/**
 * @brief Autocommit off, prepared cursor with rows left: SQLEndTran closes the
 * portal before the COMMIT and keeps the application's prepared statement,
 * which runs again afterwards.
 */
TEST_F(PortalExecutionTest, AutocommitOff_EndTranPreparedWithRowsLeft_ClosesPortalKeepsStatement)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    SQLINTEGER floor = 0;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g WHERE g > ?", SQL_NTS)));
    bindInt(&floor);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT))) << server.dump();
    int closed = server.indexOf("C:P:" + portalNameOf(stmt));
    int committed = server.indexOf("Q:COMMIT");
    ASSERT_GE(closed, 0) << server.dump();
    EXPECT_LT(closed, committed) << server.dump();
    EXPECT_EQ(server.count("C:S:"), 0) << "the application's statement is kept:\n" << server.dump();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 5));
}

/**
 * @brief Autocommit off, a cursor with rows left and another one read to the
 * end: SQLEndTran closes only the suspended one before the COMMIT (the other
 * is already closed), and that one reports 24000 after its rows in memory.
 */
TEST_F(PortalExecutionTest, AutocommitOff_EndTranWithFinishedAndSuspendedCursor_ClosesOnlySuspended)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        other, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)));
    while (SQLFetch(other) == SQL_SUCCESS)
    {
    }
    ASSERT_FALSE(((RS_STMT_INFO *)other)->iPortalActive) << "read to the end: closed";
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT))) << server.dump();
    int committed = server.indexOf("Q:COMMIT");
    int closed = server.indexOf("C:P:" + portalNameOf(stmt));
    ASSERT_GE(committed, 0) << server.dump();
    ASSERT_GE(closed, 0) << server.dump();
    EXPECT_LT(closed, committed) << server.dump();
    EXPECT_EQ(server.count("C:P:"), 1) << "only the suspended cursor is closed:\n" << server.dump();

    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2));
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("24000"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

/**
 * @brief Autocommit off, cursor read to the end: SQLEndTran sends only the
 * COMMIT; no Close('P') is added for a cursor with no rows left.
 */
TEST_F(PortalExecutionTest, AutocommitOff_EndTranAfterFullRead_NoExtraClose)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    EXPECT_EQ(fetchAll(), range(1, 5));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT))) << server.dump();
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    EXPECT_EQ(server.count("C:P:"), 0) << server.dump();
}

/**
 * @brief Turning autocommit on with a cursor that has rows left commits the
 * application's transaction; the cursor is closed before that COMMIT.
 */
TEST_F(PortalExecutionTest, AutocommitOffToOn_RowsLeft_ClosesPortalBeforeCommit)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0)));
    int closed = server.indexOf("C:P:" + portalNameOf(stmt));
    int committed = server.indexOf("Q:COMMIT");
    ASSERT_GE(closed, 0) << server.dump();
    ASSERT_GE(committed, 0) << server.dump();
    EXPECT_LT(closed, committed) << server.dump();
}

/**
 * @brief Safety net: the application's transaction ends outside the driver's
 * statement paths (here a COMMIT sent directly on the libpq connection). The
 * cursor's next batch fails with 24000 without asking the server for a
 * cursor that no longer exists.
 */
TEST_F(PortalExecutionTest, AutocommitOff_TransactionEndedElsewhere_NextBatchFails24000)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    PGconn *pg = ((RS_STMT_INFO *)stmt)->phdbc->pgConn;
    PQclear(PQexec(pg, "COMMIT"));
    server.clearEvents();

    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2)) << "the row in memory still arrives";
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("24000"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("E:" + portalNameOf(stmt)), 0) << server.dump();
}

/**
 * @brief Safety net: the server aborts the application's transaction outside
 * the driver's statement paths (here a failing SET sent directly on the libpq
 * connection). The cursor's next batch fails with 24000 without asking the
 * server; ROLLBACK then ends it and the connection runs the next statement.
 */
TEST_F(PortalExecutionTest, AutocommitOff_TransactionAbortedElsewhere_NextBatchFails24000)
{
    connect("UseDeclareFetch=1;Fetch=2;FetchRefCursor=0;TransactionErrorBehavior=0;");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    PGconn *pg = ((RS_STMT_INFO *)stmt)->phdbc->pgConn;
    server.rejectSetTimeout(true);
    PQclear(PQexec(pg, "set statement_timeout to 1000"));
    server.rejectSetTimeout(false);
    ASSERT_EQ(PQtransactionStatus(pg), PQTRANS_INERROR);
    server.clearEvents();

    SQLRETURN last = SQL_SUCCESS;
    EXPECT_EQ(fetchUntilEnd(&last), range(2, 2));
    EXPECT_EQ(last, SQL_ERROR);
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("24000"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("E:" + portalNameOf(stmt)), 0) << server.dump();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK))) << server.dump();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 3));
}

/**
 * @brief Autocommit on: the driver's own COMMIT on closing a cursor fails and
 * the transaction stays open (for example a late cancel request cancelled
 * it). The driver rolls it back, so the next statement does not fail with
 * 25P02.
 */
TEST_F(PortalExecutionTest, AutocommitOn_CursorCommitFails_RolledBack)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    server.clearEvents();

    server.rejectCommitKeepTransaction(true);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    server.rejectCommitKeepTransaction(false);
    int committed = server.indexOf("Q:COMMIT");
    int rolledBack = server.indexOf("Q:ROLLBACK");
    ASSERT_GE(committed, 0) << server.dump();
    ASSERT_GE(rolledBack, 0) << "the open transaction must be ended:\n" << server.dump();
    EXPECT_LT(committed, rolledBack) << server.dump();

    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(fetchAll(), range(1, 3));
}

/**
 * @brief SQLPrepare given SQL_NULL_DATA as the length prepares no text. The
 * server statement name is still set from the cursor name, so a later
 * SQLExecute can never address the server's unnamed statement, which may hold
 * another query.
 */
TEST_F(PortalExecutionTest, Prepare_NoText_StillNamesServerStatement)
{
    connect();
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)stmt;
    pStmt->szServerStmtName[0] = '\0';
    SQLPrepare(stmt, (SQLCHAR *)"SELECT 1", SQL_NULL_DATA);
    EXPECT_STRNE(pStmt->szServerStmtName, "");
    EXPECT_STREQ(pStmt->szServerStmtName, pStmt->szCursorName);
}

/**
 * @brief SQLEndTran on the environment handle commits each connection's
 * open transaction, with UseDeclareFetch off (unchanged behavior) and on.
 */
TEST_F(PortalExecutionTest, EndTranOnEnvironment_CommitsOpenTransaction)
{
    for (const char *extra : {"UseDeclareFetch=0;", "UseDeclareFetch=1;Fetch=2;"})
    {
        SCOPED_TRACE(extra);
        connect(extra);
        ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                    (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
        ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
            stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)));
        EXPECT_EQ(fetchAll(), range(1, 3));
        server.clearEvents();
        ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_ENV, env, SQL_COMMIT)))
            << diag(SQL_HANDLE_ENV, env);
        EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        stmt = SQL_NULL_HSTMT;
        SQLDisconnect(dbc);
    }
}

/**
 * @brief SQL_DIAG_CURSOR_ROW_COUNT keeps returning the rows in memory when the
 * result is not read through a portal (UseDeclareFetch off).
 */
TEST_F(PortalExecutionTest, DiagCursorRowCount_WithoutPortal_GivesRowsInMemory)
{
    connect("UseDeclareFetch=0;");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    SQLLEN count = 0;
    ASSERT_TRUE(SQL_SUCCEEDED(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 0, SQL_DIAG_CURSOR_ROW_COUNT,
                                              &count, 0, NULL)));
    EXPECT_EQ(count, 5);
}

/**
 * @brief A parameter bound before SQLPrepare is sent with its type in Parse,
 * and the portal binds the prepared statement under its prepare-time name.
 */
TEST_F(PortalExecutionTest, Prepared_ParamBoundBeforePrepare_TypedParseThenPortal)
{
    connect();
    SQLINTEGER floor = 4;
    bindInt(&floor);
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g WHERE g > ?", SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    std::string prepared = cursorName();
    EXPECT_GE(server.indexOf("P:" + prepared + ":1:"), 0)
        << "Parse must carry the bound parameter's type:\n" << server.dump();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1) << "the portal path was not used";
    EXPECT_EQ(fetchAll(), range(5, 6));
    EXPECT_NE(server.dump().find(":" + prepared + ":1:4"), std::string::npos) << server.dump();
}

/**
 * @brief SQLExecute decides on the portal path from the text given to
 * SQLPrepare, even when the application reuses that buffer afterwards. A text
 * with no parameter marker and no escape clause is kept in the application's
 * buffer, which ODBC lets it change once SQLPrepare returns.
 */
TEST_F(PortalExecutionTest, Prepared_SqlBufferReusedAfterPrepare_UsesPrepareTimeDecision)
{
    connect();
    char sql[64];
    snprintf(sql, sizeof(sql), "%s", "SELECT g FROM generate_series(1, 5) g");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(stmt, (SQLCHAR *)sql, SQL_NTS)))
        << diag(SQL_HANDLE_STMT, stmt);
    snprintf(sql, sizeof(sql), "%s", "DELETE FROM t");  // legal after SQLPrepare

    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(rowCount(), -1) << "the decision must come from the prepared SELECT";
    EXPECT_EQ(fetchAll(), range(1, 5));
}

/**
 * @brief Autocommit on: a result that fits in the first batch closes its
 * portal and commits the driver's transaction during SQLExecute, so the
 * session is not left in a transaction that SQLEndTran would not end.
 */
TEST_F(PortalExecutionTest, AutocommitOn_ResultInFirstBatch_ClosedAndCommittedAtOnce)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLPrepare(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 1) g", SQL_NTS)));
    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecute(stmt))) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    EXPECT_EQ(server.count("C:P:"), 0) << "the COMMIT ends the portal:\n" << server.dump();
    EXPECT_FALSE(((RS_STMT_INFO *)stmt)->iPortalActive);
    EXPECT_EQ(rowCount(), -1);
    EXPECT_EQ(fetchAll(), range(1, 1));

    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT)));
    EXPECT_EQ(server.count("Q:"), 0) << "no transaction may be left open:\n" << server.dump();
}

/**
 * @brief Autocommit on: reading a result to its end closes the portal and
 * commits with the last batch, before the application calls anything else.
 */
TEST_F(PortalExecutionTest, AutocommitOn_ReadToEnd_ClosedAndCommittedWithLastBatch)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    EXPECT_EQ(fetchAll(), range(1, 5));
    EXPECT_EQ(server.count("Q:COMMIT"), 1) << server.dump();
    EXPECT_EQ(server.count("C:P:"), 0) << "the COMMIT ends the portal:\n" << server.dump();
    EXPECT_FALSE(((RS_STMT_INFO *)stmt)->iPortalActive);

    server.clearEvents();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFreeStmt(stmt, SQL_CLOSE)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT)));
    EXPECT_EQ(server.count("C:"), 0) << "the portal was closed once:\n" << server.dump();
    EXPECT_EQ(server.count("Q:"), 0) << server.dump();
}

/**
 * @brief An internal SQL_DROP (here from SQLFreeConnect) clears the portal
 * state without waiting for the connection lock or sending Close and COMMIT.
 * The execute thread is not joined on that path, and the session is about to
 * end, which drops the portal on the server.
 */
TEST_F(PortalExecutionTest, FreeConnectWithOpenCursor_InternalDropSendsNothing)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    ASSERT_TRUE(((RS_STMT_INFO *)stmt)->iPortalActive);
    server.clearEvents();

    // No SQLDisconnect first: the driver manager would refuse that, but the
    // driver's own SQLFreeConnect drops every statement internally.
    stmt = SQL_NULL_HSTMT;
    EXPECT_TRUE(SQL_SUCCEEDED(SQLFreeHandle(SQL_HANDLE_DBC, dbc)));
    dbc = SQL_NULL_HDBC;
    EXPECT_EQ(server.count("C:P:"), 0) << server.dump();
    EXPECT_EQ(server.count("Q:COMMIT"), 0) << server.dump();
}

/**
 * @brief SQL_ATTR_TXN_ISOLATION on an idle connection: Redshift runs only
 * SERIALIZABLE, so another valid value is stored as SERIALIZABLE with 01S02,
 * with UseDeclareFetch on and off. An idle statement and a fully read cursor
 * on the connection do not block it, and nothing is sent to the server.
 */
TEST_F(PortalExecutionTest, TxnIsolation_IdleConnection_ValueChangedNothingSent)
{
    for (const char *extra : {"UseDeclareFetch=1;Fetch=2;FetchRefCursor=0;", "UseDeclareFetch=0;"})
    {
        SCOPED_TRACE(extra);
        connect(extra);
        SQLHSTMT idle = SQL_NULL_HSTMT;
        ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &idle), SQL_SUCCESS);
        ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
            stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 3) g", SQL_NTS)));
        EXPECT_EQ(fetchAll(), range(1, 3));
        server.clearEvents();

        EXPECT_EQ(SQLSetConnectAttr(dbc, SQL_ATTR_TXN_ISOLATION,
                                    (SQLPOINTER)SQL_TXN_READ_COMMITTED, 0),
                  SQL_SUCCESS_WITH_INFO);
        EXPECT_NE(diag(SQL_HANDLE_DBC, dbc).find("01S02"), std::string::npos)
            << diag(SQL_HANDLE_DBC, dbc);
        SQLUINTEGER level = 0;
        EXPECT_TRUE(SQL_SUCCEEDED(SQLGetConnectAttr(dbc, SQL_ATTR_TXN_ISOLATION, &level, 0, NULL)));
        EXPECT_EQ(level, (SQLUINTEGER)SQL_TXN_SERIALIZABLE);
        EXPECT_EQ(server.count("Q:"), 0) << server.dump();

        SQLFreeHandle(SQL_HANDLE_STMT, idle);
        SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        stmt = SQL_NULL_HSTMT;
        SQLDisconnect(dbc);
    }
}

/** @brief libpqCancelPortal rejects a null statement handle. */
TEST_F(PortalExecutionTest, CancelPortal_NullStatement_InvalidHandle)
{
    EXPECT_EQ(libpqCancelPortal(NULL), SQL_INVALID_HANDLE);
}

/**
 * @brief The application's transaction ends while a batch read waits for the
 * connection lock. The read reports 24000, not the end of the result, and
 * clears the flag so the next execution on the handle starts clean.
 */
TEST_F(PortalExecutionTest, PortalFetch_TransactionEndedWhileWaitingForLock_Reports24000)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT,
                                                (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 6) g", SQL_NTS)));
    ASSERT_TRUE(SQL_SUCCEEDED(SQLFetch(stmt)));
    RS_STMT_INFO *pStmt = (RS_STMT_INFO *)stmt;
    RS_CONN_INFO *pConn = pStmt->phdbc;
    ASSERT_TRUE(pStmt->iPortalSuspended);

    rsLockSem(pConn->hSemMultiStmt);
    std::atomic<bool> started(false);
    std::atomic<long> fetched(-2);
    std::thread reader([&]() {
        started = true;
        fetched = libpqPortalFetchNextBatch(pStmt);
    });
    while (!started)
    {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the reader is now waiting

    // What a COMMIT or ROLLBACK of the application's transaction does to its
    // cursors (endPortalsOfEndedTransaction).
    libpqPortalClose(pStmt, FALSE);
    pStmt->iPortalEndedByTransaction = 1;
    rsUnlockSem(pConn->hSemMultiStmt);
    reader.join();

    EXPECT_EQ(fetched.load(), -1) << "a cursor ended by its transaction must not look fully read";
    EXPECT_NE(diag(SQL_HANDLE_STMT, stmt).find("24000"), std::string::npos)
        << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_FALSE(pStmt->iPortalEndedByTransaction);
}

/** @brief SQLFetchScroll(SQL_FETCH_NEXT) reads a portal cursor in batches, as SQLFetch does. */
TEST_F(PortalExecutionTest, FetchScrollNext_ReadsPortalCursor)
{
    connect();
    ASSERT_TRUE(SQL_SUCCEEDED(SQLExecDirect(
        stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 5) g", SQL_NTS)));
    std::vector<int> values;
    SQLRETURN rc;
    while ((rc = SQLFetchScroll(stmt, SQL_FETCH_NEXT, 0)) != SQL_NO_DATA)
    {
        ASSERT_TRUE(SQL_SUCCEEDED(rc)) << diag(SQL_HANDLE_STMT, stmt);
        SQLINTEGER v = 0;
        ASSERT_TRUE(SQL_SUCCEEDED(SQLGetData(stmt, 1, SQL_C_SLONG, &v, 0, NULL)));
        values.push_back(v);
    }
    EXPECT_EQ(values, range(1, 5));
    EXPECT_FALSE(((RS_STMT_INFO *)stmt)->iPortalActive);
}

/**
 * @brief Asynchronous SQLPrepare and SQLExecute with UseDeclareFetch off use
 * the server statement name saved at prepare, also after SQLSetCursorName.
 */
TEST_F(PortalExecutionTest, AsyncPrepareExecute_UseDeclareFetchOff_UsesSavedStatementName)
{
    connect("UseDeclareFetch=0;");
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetStmtAttr(stmt, SQL_ATTR_ASYNC_ENABLE,
                                             (SQLPOINTER)SQL_ASYNC_ENABLE_ON, 0)));
    SQLRETURN rc;
    while ((rc = SQLPrepare(stmt, (SQLCHAR *)"SELECT g FROM generate_series(1, 4) g", SQL_NTS))
           == SQL_STILL_EXECUTING)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(SQL_SUCCEEDED(rc)) << diag(SQL_HANDLE_STMT, stmt);
    std::string prepared = ((RS_STMT_INFO *)stmt)->szServerStmtName;
    ASSERT_FALSE(prepared.empty());
    ASSERT_TRUE(SQL_SUCCEEDED(SQLSetCursorName(stmt, (SQLCHAR *)"renamed_cursor", SQL_NTS)));
    server.clearEvents();

    while ((rc = SQLExecute(stmt)) == SQL_STILL_EXECUTING)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(SQL_SUCCEEDED(rc)) << diag(SQL_HANDLE_STMT, stmt);
    EXPECT_EQ(server.count("B::" + prepared + ":"), 1) << server.dump();
    std::vector<int> values;
    while ((rc = SQLFetch(stmt)) != SQL_NO_DATA)
    {
        ASSERT_TRUE(SQL_SUCCEEDED(rc)) << diag(SQL_HANDLE_STMT, stmt);
        SQLINTEGER v = 0;
        ASSERT_TRUE(SQL_SUCCEEDED(SQLGetData(stmt, 1, SQL_C_SLONG, &v, 0, NULL)));
        values.push_back(v);
    }
    EXPECT_EQ(values, range(1, 4));
}

/**
 * @brief A cursor opened on another thread while SQL_ATTR_TXN_ISOLATION is
 * being set (after the setter's unlocked check, before it takes the
 * connection lock). The setter checks again under the lock: a cursor with
 * rows left on the server refuses the change as busy, and a fully read one is
 * closed (nothing is sent) before the value is stored.
 */
TEST_F(PortalExecutionTest, TxnIsolation_CursorOpenedWhileSetterWaits_CheckedUnderLock)
{
    connect();
    SQLHSTMT other = SQL_NULL_HSTMT;
    ASSERT_EQ(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other), SQL_SUCCESS);
    RS_STMT_INFO *pOther = (RS_STMT_INFO *)other;
    RS_CONN_INFO *pConn = pOther->phdbc;

    for (int rowsLeft = 1; rowsLeft >= 0; rowsLeft--)
    {
        SCOPED_TRACE(rowsLeft ? "rows left on the server" : "fully read");
        server.clearEvents();
        rsLockSem(pConn->hSemMultiStmt);
        std::atomic<bool> started(false);
        std::atomic<int> rc(-100);
        std::thread setter([&]() {
            started = true;
            rc = SQLSetConnectAttr(dbc, SQL_ATTR_TXN_ISOLATION, (SQLPOINTER)SQL_TXN_READ_COMMITTED, 0);
        });
        while (!started)
        {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the setter now waits for the lock

        // What another thread opening a UseDeclareFetch cursor leaves behind.
        pOther->iPortalActive = 1;
        pOther->iPortalNeedsCommit = 1;
        pOther->iPortalSuspended = rowsLeft;
        rsUnlockSem(pConn->hSemMultiStmt);
        setter.join();

        if (rowsLeft)
        {
            EXPECT_EQ(rc.load(), SQL_ERROR);
            EXPECT_NE(diag(SQL_HANDLE_DBC, dbc).find("Connection is busy"), std::string::npos)
                << diag(SQL_HANDLE_DBC, dbc);
            EXPECT_TRUE(pOther->iPortalActive) << "a refused change must leave the cursor open";
            libpqForgetPortal(pOther);
        }
        else
        {
            EXPECT_EQ(rc.load(), SQL_SUCCESS_WITH_INFO) << diag(SQL_HANDLE_DBC, dbc);
            EXPECT_FALSE(pOther->iPortalActive) << "a fully read cursor is closed first";
            EXPECT_EQ(server.count("Q:"), 0) << server.dump();
        }
    }
    SQLFreeHandle(SQL_HANDLE_STMT, other);
}

#endif // !WIN32
