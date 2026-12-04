#pragma once
#include "db_func.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <poll.h>
#include <unistd.h>
#include <cstring>
#include <cerrno>
#include <algorithm>

namespace telemetry {
class JournalSocket {
    int fd_ = -1;
    static constexpr const char* path_ = "/run/smart-home/telemetry.sock";
public:
    JournalSocket() {
        if (mkdir("/run/smart-home", 0755) != 0 && errno != EEXIST) throw std::runtime_error("Cannot create telemetry socket directory");
        fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd_ < 0) throw std::runtime_error("Cannot create telemetry socket");
        sockaddr_un addr{}; addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path_, sizeof(addr.sun_path)-1);
        unlink(path_);
        if (bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(fd_, 8) < 0) { close(fd_); fd_=-1; throw std::runtime_error("Cannot bind telemetry socket"); }
        chmod(path_, 0660);
    }
    ~JournalSocket() { if (fd_ >= 0) { close(fd_); unlink(path_); } }
    void serve(sqlite3* db, sqlite3* telemetry_db) {
        pollfd p{fd_, POLLIN, 0};
        if (poll(&p, 1, 100) <= 0 || !(p.revents & POLLIN)) return;
        int client = accept(fd_, nullptr, nullptr); if (client < 0) return;
        timeval timeout{1, 0}; setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)); setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        try {
            std::string request;
            char byte;
            while (request.size() < 64 && recv(client, &byte, 1, 0) == 1) {
                request.push_back(byte);
                if (byte == '\n') break;
            }
            const std::string since_prefix = "measurements_since ";
            if (request == "measurements\n" || request.rfind(since_prefix, 0) == 0) {
                const bool incremental = request.rfind(since_prefix, 0) == 0;
                auto query = db::prepare(telemetry_db, incremental
                    ? "SELECT rowid,id,device_id,value,type,unit,serial,timestamp FROM telemetry WHERE rowid > ?1 ORDER BY rowid ASC LIMIT 1000"
                    : "SELECT seq,id,device_id,value,type,unit,serial,timestamp FROM (SELECT rowid AS seq,*,row_number() OVER (PARTITION BY device_id,type ORDER BY rowid DESC) AS position FROM telemetry) WHERE position <= 100 ORDER BY seq ASC");
                if (incremental) {
                    const auto value = request.substr(since_prefix.size());
                    size_t consumed = 0;
                    const auto seq = std::stoll(value, &consumed);
                    if (seq < 0 || consumed + 1 != value.size() || value[consumed] != '\n') throw std::invalid_argument("invalid measurements cursor");
                    db::check(telemetry_db, sqlite3_bind_int64(query.get(), 1, seq));
                }
                nlohmann::json result = nlohmann::json::array(); int rc;
                while ((rc=sqlite3_step(query.get())) == SQLITE_ROW) {
                    result.push_back({{"seq",sqlite3_column_int64(query.get(),0)}, {"id",db::text(query.get(),1)},{"device_id",db::text(query.get(),2)}, {"value",sqlite3_column_double(query.get(),3)}, {"type",db::text(query.get(),4)}, {"unit",db::text(query.get(),5)}, {"serial",sqlite3_column_int64(query.get(),6)}, {"timestamp",sqlite3_column_int64(query.get(),7)}});
                }
                if (rc != SQLITE_DONE) db::check(telemetry_db, rc);
                std::string response=result.dump()+"\n"; size_t sent=0;
                while (sent<response.size()) { ssize_t count=send(client,response.data()+sent,response.size()-sent,MSG_NOSIGNAL); if (count<=0) break; sent+=static_cast<size_t>(count); }
                close(client); return;
            }
            if (request != "journal\n") { close(client); return; }
            auto statement = db::prepare(db, "SELECT id,text,timestamp FROM journal ORDER BY timestamp DESC,rowid DESC LIMIT 40");
            nlohmann::json rows=nlohmann::json::array(); int rc;
            while ((rc=sqlite3_step(statement.get())) == SQLITE_ROW) {
                std::string body=db::text(statement.get(),1), text=body;
                auto json=nlohmann::json::parse(body,nullptr,false);
                if (json.is_object() && json.contains("text") && json["text"].is_string()) text=json["text"].get<std::string>();
                rows.push_back({{"id",db::text(statement.get(),0)},{"text",text},{"timestamp",sqlite3_column_int64(statement.get(),2)}});
            }
            if (rc != SQLITE_DONE) db::check(db,rc);
            std::reverse(rows.begin(),rows.end());
            std::string response=rows.dump()+"\n"; size_t sent=0;
            while (sent<response.size()) { ssize_t count=send(client,response.data()+sent,response.size()-sent,MSG_NOSIGNAL); if (count<=0) break; sent+=static_cast<size_t>(count); }
        } catch (const std::exception& e) { std::cerr << "Journal socket: " << e.what() << '\n'; }
        close(client);
    }
};
}
