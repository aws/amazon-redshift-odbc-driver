/*
 * Copyright Amazon.com, Inc. or its affiliates. All rights reserved.
 *
 * A scripted server on the loopback interface for libpq tests: it completes
 * startup, answers the first query with bytes the test chooses, and can
 * hold the connection open or close it. Plain TCP, no TLS; it listens on
 * 127.0.0.1 only.
 */

#pragma once

#include "common.h"

#ifdef WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "libpq-fe.h"

namespace {

// Time and size margins shared by the tests. Each one is tied to the value it
// is compared with, so changing a hold does not leave a stale threshold.

// How long the scripted server waits for the client before it gives up.
constexpr int kServerWaitSeconds = 10;
// The client's connect timeout.
constexpr int kConnectTimeoutSeconds = 10;
// The server checks its stop flag this often while it holds a connection.
constexpr int kSleepSliceMs = 20;
// A client that does not return within this limit fails the test.
constexpr std::chrono::seconds kDefaultRunLimit(20);
// How long a silent server keeps the connection open after its reply. A
// client that fails at once is done long before; one that waits for the
// server ends only when this time is up.
constexpr int kSilentHoldMs = 3000;
// "At once" means at least one second sooner than the hold ends.
constexpr double kFailsAtOnceSeconds = kSilentHoldMs / 1000.0 - 1.0;
// A column length that no row in these tests can satisfy.
constexpr int32_t kOversizedLength = 1000000;
// Gap between the two pieces of a message that arrives split.
constexpr int kSplitGapMs = 1500;
// A client that waits for the second piece waits nearly the whole gap; half
// a second less leaves room for timer slack.
constexpr double kMinWaitSeconds = kSplitGapMs / 1000.0 - 0.5;
// CPU a waiting client may use. A spinning one uses about as much CPU as
// wall time, so this is far below any spin and far above an idle wait.
constexpr double kMaxIdleCpuSeconds = 0.5;

#ifdef WIN32
typedef SOCKET Sock;
const Sock kNoSock = INVALID_SOCKET;
void closeSock(Sock s) { closesocket(s); }
#else
typedef int Sock;
const Sock kNoSock = -1;
void closeSock(Sock s) { close(s); }
#endif

void be32(std::string &out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>((v >> shift) & 0xff));
    }
}

void be16(std::string &out, uint16_t v) {
    out.push_back(static_cast<char>(v >> 8));
    out.push_back(static_cast<char>(v & 0xff));
}

std::string message(char type, const std::string &body) {
    std::string out(1, type);
    be32(out, 4 + static_cast<uint32_t>(body.size()));
    return out + body;
}

// RowDescription for one text column named "c".
std::string rowDescription() {
    std::string body;
    be16(body, 1);
    body += std::string("c") + '\0';
    be32(body, 0);   // table oid
    be16(body, 0);   // attribute number
    be32(body, 25);  // type oid: text
    be16(body, 0xffff);  // type size -1
    be32(body, 0xffffffffu);  // type modifier -1
    be16(body, 0);   // text format
    return message('T', body);
}

// DataRow with one column: the declared length and the bytes actually present.
std::string dataRow(int32_t declaredLength, const std::string &value) {
    std::string body;
    be16(body, 1);
    be32(body, static_cast<uint32_t>(declaredLength));
    return message('D', body + value);
}

std::string commandComplete() { return message('C', std::string("SELECT 1") + '\0'); }
std::string readyForQuery() { return message('Z', "I"); }

struct Script {
    bool offerCompression = false;       // answer the client's request with a 'z' message
    std::string startupCompression;      // its body; default is "zstd" and a NUL
    std::string beforeAuthentication;    // raw bytes sent before AuthenticationOk
    std::string afterQuery;              // sent when the client's query arrives
    int holdMillis = 0;                  // then wait this long...
    std::string afterHold;               // ...and send this
    int finalHoldMillis = 0;             // then keep the connection open this long
};

// Accepts one connection, completes startup without authentication, answers
// the first query with the script, then closes.
class ScriptedServer {
public:
    // "later" scripts serve the connections after the first, for reconnect tests.
    explicit ScriptedServer(Script script, std::vector<Script> later = {})
        : m_script(std::move(script)), m_later(std::move(later)) {
#ifdef WIN32
        static const bool ready = []() {
            WSADATA data;
            return WSAStartup(MAKEWORD(2, 2), &data) == 0;
        }();
        if (!ready) return;
#endif
        m_listener = socket(AF_INET, SOCK_STREAM, 0);
        if (m_listener == kNoSock) return;
        sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // loopback only
        addr.sin_port = 0;
        socklen_t len = sizeof(addr);
        if (bind(m_listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            listen(m_listener, 1) != 0 ||
            getsockname(m_listener, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
            closeSock(m_listener);
            m_listener = kNoSock;
            return;
        }
        m_port = ntohs(addr.sin_port);
        m_thread = std::thread([this]() {
            serve();
            for (const Script &next : m_later) {
                if (m_stop) break;
                m_script = next;
                serve();
            }
        });
    }

    ~ScriptedServer() {
        m_stop = true;
        if (m_thread.joinable()) m_thread.join();
        if (m_listener != kNoSock) closeSock(m_listener);
    }

    bool started() const { return m_port != 0; }
    int port() const { return m_port; }

private:
    bool readable(Sock s, int seconds) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        timeval tv;
        tv.tv_sec = seconds;
        tv.tv_usec = 0;
        return select(static_cast<int>(s) + 1, &set, NULL, NULL, &tv) > 0;
    }

    bool receiveExact(Sock s, char *buf, size_t n) {
        size_t got = 0;
        while (got < n) {
            if (m_stop || !readable(s, kServerWaitSeconds)) return false;
            int r = recv(s, buf + got, static_cast<int>(n - got), 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    }

    bool sendAll(Sock s, const std::string &data) {
        size_t sent = 0;
        while (sent < data.size()) {
            int r = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
            if (r <= 0) return false;
            sent += static_cast<size_t>(r);
        }
        return true;
    }

    void sleepFor(int millis) {
        for (int waited = 0; waited < millis && !m_stop; waited += kSleepSliceMs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kSleepSliceMs));
        }
    }

    void serve() {
        if (!readable(m_listener, kServerWaitSeconds)) return;
        Sock c = accept(m_listener, NULL, NULL);
        if (c == kNoSock) return;

        char header[4];
        if (receiveExact(c, header, 4)) {
            uint32_t length = (static_cast<uint8_t>(header[0]) << 24) |
                              (static_cast<uint8_t>(header[1]) << 16) |
                              (static_cast<uint8_t>(header[2]) << 8) |
                              static_cast<uint8_t>(header[3]);
            std::string startup(length > 4 && length < 65536 ? length - 4 : 0, '\0');
            if (!startup.empty() && receiveExact(c, &startup[0], startup.size())) {
                std::string reply = m_script.beforeAuthentication;
                if (m_script.offerCompression &&
                    startup.find("compression") != std::string::npos) {
                    reply += message('z', m_script.startupCompression.empty()
                                              ? std::string("zstd") + '\0'
                                              : m_script.startupCompression);
                }
                std::string ok;
                be32(ok, 0);
                reply += message('R', ok);
                reply += message('S', std::string("server_version") + '\0' + "8.0.2" + '\0');
                reply += message('S', std::string("client_encoding") + '\0' + "UTF8" + '\0');
                std::string key;
                be32(key, 1);
                be32(key, 2);
                reply += message('K', key);
                reply += readyForQuery();
                if (sendAll(c, reply)) {
                    answerQuery(c);
                }
            }
        }
        closeSock(c);
    }

    // Reads one frontend message: type byte, length and body.
    bool readMessage(Sock c, char *type, std::string *body) {
        if (!receiveExact(c, type, 1)) return false;
        char len[4];
        if (!receiveExact(c, len, 4)) return false;
        uint32_t length = (static_cast<uint8_t>(len[0]) << 24) |
                          (static_cast<uint8_t>(len[1]) << 16) |
                          (static_cast<uint8_t>(len[2]) << 8) | static_cast<uint8_t>(len[3]);
        body->assign(length > 4 && length < 65536 ? length - 4 : 0, '\0');
        return body->empty() || receiveExact(c, &(*body)[0], body->size());
    }

    void answerQuery(Sock c) {
        char type;
        std::string body;
        if (!readMessage(c, &type, &body)) return;

        if (!sendAll(c, m_script.afterQuery)) return;
        sleepFor(m_script.holdMillis);
        if (!m_script.afterHold.empty() && !sendAll(c, m_script.afterHold)) return;
        sleepFor(m_script.finalHoldMillis);
    }

    Script m_script;
    std::vector<Script> m_later;
    Sock m_listener = kNoSock;
    int m_port = 0;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

struct Outcome {
    ExecStatusType status = PGRES_EMPTY_QUERY;
    std::string error;
    int rows = -1;
    std::string firstValue;
    bool firstIsNull = false;    // PQgetisnull for row 0, column 0
    std::string compression;     // PQcompression after the query; empty when none
    ConnStatusType connStatus = CONNECTION_OK;
    bool drained = false;        // PQgetResult returned NULL within a few calls
    double cpuSeconds = 0;
    double wallSeconds = 0;
};

// Connects to the server and runs one query on its own thread, so a client
// that never returns fails the test instead of hanging it.
class LibpqMalformedServerTest : public ::testing::Test {
protected:
    bool run(const Script &script, const char *compression, Outcome *out,
             std::chrono::seconds limit = kDefaultRunLimit, int outputNbytes = 0) {
        ScriptedServer server(script);
        EXPECT_TRUE(server.started());
        if (!server.started()) return false;

        std::string conninfo = "host=127.0.0.1 port=" + std::to_string(server.port()) +
                               " dbname=d user=u sslmode=disable connect_timeout=" +
                               std::to_string(kConnectTimeoutSeconds) +
                               " compression=" + compression;
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> finished = done->get_future();
        auto result = std::make_shared<Outcome>();
        std::thread([conninfo, done, result, outputNbytes]() {
            PGconn *conn = PQconnectdb(conninfo.c_str());
            if (PQstatus(conn) != CONNECTION_OK) {
                result->error = std::string("connect failed: ") + PQerrorMessage(conn);
                result->connStatus = PQstatus(conn);
                PQfinish(conn);
                done->set_value();
                return;
            }
            std::clock_t cpuStart = std::clock();
            auto wallStart = std::chrono::steady_clock::now();
            if (outputNbytes > 0) PQsetOutputNbytes(conn, outputNbytes);
            PGresult *res = PQexec(conn, "SELECT 1");
            if (char *algorithms = PQcompression(conn)) {
                result->compression = algorithms;
                free(algorithms);
            }
            result->cpuSeconds = static_cast<double>(std::clock() - cpuStart) / CLOCKS_PER_SEC;
            result->wallSeconds = std::chrono::duration<double>(
                                      std::chrono::steady_clock::now() - wallStart).count();
            if (res != NULL) {
                result->status = PQresultStatus(res);
                result->error = PQresultErrorMessage(res);
                if (result->status == PGRES_TUPLES_OK) {
                    result->rows = PQntuples(res);
                    if (result->rows > 0) {
                        result->firstIsNull = PQgetisnull(res, 0, 0) != 0;
                        if (!result->firstIsNull) {
                            result->firstValue = PQgetvalue(res, 0, 0);
                        }
                    }
                }
                PQclear(res);
            }
            result->connStatus = PQstatus(conn);
            if (result->error.empty()) result->error = PQerrorMessage(conn);
            // The driver drains results with PQgetResult until NULL; it must end.
            for (int call = 0; call < 3 && !result->drained; call++) {
                PGresult *more = PQgetResult(conn);
                if (more == NULL) {
                    result->drained = true;
                } else {
                    PQclear(more);
                }
            }
            PQfinish(conn);
            done->set_value();
        }).detach();

        if (finished.wait_for(limit) != std::future_status::ready) {
            ADD_FAILURE() << "the client did not return within " << limit.count() << " s";
            // Stopping the server (end of this function) closes its socket,
            // which lets a client that waits on it fail and exit.
            return false;
        }
        *out = *result;
        return true;
    }
};

std::string validRow(const std::string &value) {
    return rowDescription() + dataRow(static_cast<int32_t>(value.size()), value) +
           commandComplete() + readyForQuery();
}

}  // namespace
