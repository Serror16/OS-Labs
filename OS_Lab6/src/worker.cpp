#include "wire.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <unordered_map>

namespace {

using Clock = std::chrono::steady_clock;

struct Pending {
    std::string identity;
    Clock::time_point deadline;
};

class Worker {
    int id_, child_id_ = -1;
    HANDLE stop_event_ = nullptr;
    wire::Context context_;
    wire::Socket upstream_{context_, ZMQ_ROUTER};
    std::unique_ptr<wire::Socket> child_;
    std::map<std::string, std::int64_t> values_;
    std::unordered_map<std::uint64_t, Pending> pending_;

    void link(int id, const std::string& endpoint) {
        std::unique_ptr<wire::Socket> next;
        if (id != -1) {
            next = std::make_unique<wire::Socket>(context_, ZMQ_DEALER);
            next->connect(endpoint);
        }
        child_ = std::move(next);
        child_id_ = id;
    }

    void reply(const std::string& identity, std::uint64_t serial,
               const std::string& status, const std::string& value = {}) {
        if (!upstream_.send_to(identity, wire::encode({serial, status, value})))
            std::cerr << "[worker id=" << id_ << "] reply failed\n";
    }

    void from_parent() {
        const std::string identity = upstream_.recv();
        const std::string body = upstream_.recv();
        wire::Request r;
        if (!wire::decode(body, r)) return;
        if (r.target != id_) {
            if (!child_ || !child_->send(body)) reply(identity, r.serial, "DOWN");
            else pending_[r.serial] = {identity, Clock::now() + std::chrono::seconds(2)};
            return;
        }
        if (r.op == "PING") reply(identity, r.serial, "OK");
        else if (r.op == "GET") {
            if (!wire::key(r.a)) { reply(identity, r.serial, "BAD"); return; }
            const auto found = values_.find(r.a);
            if (found == values_.end()) reply(identity, r.serial, "MISS");
            else reply(identity, r.serial, "OK", std::to_string(found->second));
        } else if (r.op == "SET") {
            std::int64_t value = 0;
            if (!wire::key(r.a) || !wire::number(r.b, value))
                reply(identity, r.serial, "BAD");
            else { values_[r.a] = value; reply(identity, r.serial, "OK"); }
        } else if (r.op == "LINK") {
            int next = -1;
            if (!wire::number(r.a, next)) { reply(identity, r.serial, "BAD"); return; }
            try {
                link(next, r.b);
                std::cerr << "[worker id=" << id_ << " pid=" << GetCurrentProcessId()
                          << "] child=" << child_id_ << '\n';
                reply(identity, r.serial, "OK");
            } catch (const std::exception&) { reply(identity, r.serial, "BAD"); }
        }
    }

    void from_child() {
        wire::Reply r;
        if (!wire::decode(child_->recv(), r)) return;
        const auto found = pending_.find(r.serial);
        if (found == pending_.end()) return;
        reply(found->second.identity, r.serial, r.status, r.value);
        pending_.erase(found);
    }

public:
    Worker(int id, const std::string& endpoint, int child,
           const std::string& child_endpoint, const std::string& event_name)
        : id_(id) {
        const std::wstring name(event_name.begin(), event_name.end());
        stop_event_ = OpenEventW(SYNCHRONIZE, FALSE, name.c_str());
        if (!stop_event_) throw std::runtime_error("OpenEventW: " + std::to_string(GetLastError()));
        upstream_.bind(endpoint);
        link(child, child_endpoint);
        std::cerr << "[worker id=" << id_ << " pid=" << GetCurrentProcessId() << "] ready\n";
    }

    ~Worker() { if (stop_event_) CloseHandle(stop_event_); }

    void run() {
        while (true) {
            const DWORD stop = WaitForSingleObject(stop_event_, 0);
            if (stop == WAIT_OBJECT_0) break;
            if (stop == WAIT_FAILED) throw std::runtime_error("WaitForSingleObject: " +
                                                              std::to_string(GetLastError()));
            zmq_pollitem_t sockets[2] = {
                {upstream_.ptr, 0, ZMQ_POLLIN, 0},
                {child_ ? child_->ptr : nullptr, 0,
                 static_cast<short>(child_ ? ZMQ_POLLIN : 0), 0}
            };
            if (zmq_poll(sockets, child_ ? 2 : 1, 50) < 0)
                throw wire::error("zmq_poll");
            if (child_ && (sockets[1].revents & ZMQ_POLLIN)) from_child();
            if (sockets[0].revents & ZMQ_POLLIN) from_parent();
            const auto now = Clock::now();
            for (auto it = pending_.begin(); it != pending_.end();) {
                if (now < it->second.deadline) { ++it; continue; }
                reply(it->second.identity, it->first, "DOWN");
                it = pending_.erase(it);
            }
        }
        std::cerr << "[worker id=" << id_ << " pid=" << GetCurrentProcessId() << "] stopped\n";
    }
};

} // namespace

int main(int argc, char** argv) {
    int id = 0, child = 0;
    if (argc != 6 || !wire::number(argv[1], id) || !wire::number(argv[3], child)) {
        std::cerr << "worker arguments: id endpoint child-id child-endpoint stop-event\n";
        return 2;
    }
    try { Worker(id, argv[2], child, argv[4], argv[5]).run(); }
    catch (const std::exception& e) {
        std::cerr << "[worker id=" << id << "] fatal: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
