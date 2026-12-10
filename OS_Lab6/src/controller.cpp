#include "wire.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
std::atomic<bool> interrupted{false};

BOOL WINAPI on_console_event(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT || event == CTRL_CLOSE_EVENT) {
        interrupted = true;
        return TRUE;
    }
    return FALSE;
}

std::runtime_error win_error(const char* operation) {
    return std::runtime_error(std::string(operation) + ": GetLastError=" +
                              std::to_string(GetLastError()));
}

std::wstring worker_path() {
    wchar_t path[32768];
    const DWORD size = GetModuleFileNameW(nullptr, path, 32768);
    if (size == 0 || size == 32768) throw win_error("GetModuleFileNameW");
    return (std::filesystem::path(path).parent_path() / L"lab678_worker.exe").wstring();
}

struct Node {
    int parent = -1, child = -1;
    DWORD pid = 0;
    HANDLE process = nullptr, stop_event = nullptr;
    bool ended = false;
    std::string endpoint;
};

struct Pending {
    char kind; // P = ping, G = get, S = set.
    int target;
    std::string key;
    Clock::time_point deadline;
};

struct Input {
    std::mutex mutex;
    std::deque<std::string> lines;
    std::atomic<bool> eof{false};
};

DWORD WINAPI read_console(LPVOID argument) {
    std::unique_ptr<std::shared_ptr<Input>> owner(
        static_cast<std::shared_ptr<Input>*>(argument));
    const auto shared = *owner;
    std::cerr << "[controller input tid=" << GetCurrentThreadId() << "] started\n";
    for (std::string line; std::getline(std::cin, line);) {
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->lines.push_back(std::move(line));
    }
    shared->eof = true;
    return 0;
}

class Controller {
    std::wstring executable_ = worker_path();
    wire::Context context_;
    std::map<int, Node> nodes_;
    std::map<int, std::unique_ptr<wire::Socket>> heads_;
    std::unordered_map<std::uint64_t, Pending> pending_;
    std::shared_ptr<Input> input_ = std::make_shared<Input>();
    std::uint64_t serial_ = 1, generation_ = 0;
    std::optional<std::uint64_t> waiting_;
    std::optional<wire::Reply> answer_;
    bool quit_ = false;

    std::unique_ptr<wire::Socket> connect(const std::string& endpoint) {
        auto socket = std::make_unique<wire::Socket>(context_, ZMQ_DEALER);
        socket->connect(endpoint);
        return socket;
    }

    std::string available_endpoint() {
        wire::Socket reservation(context_, ZMQ_ROUTER);
        reservation.bind("tcp://127.0.0.1:*");
        char address[256] = {};
        size_t length = sizeof(address);
        if (zmq_getsockopt(reservation.ptr, ZMQ_LAST_ENDPOINT, address, &length))
            throw wire::error("ZMQ_LAST_ENDPOINT");
        return address;
    }

    wire::Socket* route(int id) {
        auto found = nodes_.find(id);
        if (found == nodes_.end()) return nullptr;
        for (std::size_t n = 0; n <= nodes_.size(); ++n) {
            if (found->second.parent == -1) {
                auto head = heads_.find(found->first);
                return head == heads_.end() ? nullptr : head->second.get();
            }
            found = nodes_.find(found->second.parent);
            if (found == nodes_.end()) return nullptr;
        }
        return nullptr;
    }

    bool send(int id, const wire::Request& request) {
        auto* socket = route(id);
        return socket && socket->send(wire::encode(request));
    }

    void print(const Pending& p, const wire::Reply& r) {
        if (p.kind == 'P') {
            std::cout << "Ok: " << (r.status == "OK" ? 1 : 0) << std::endl;
        } else if (r.status == "OK") {
            std::cout << "Ok:" << p.target;
            if (p.kind == 'G') std::cout << ": " << r.value;
            std::cout << std::endl;
        } else if (p.kind == 'G' && r.status == "MISS") {
            std::cout << "Ok:" << p.target << ": '" << p.key << "' not found" << std::endl;
        } else {
            std::cout << "Error:" << p.target << ": "
                      << (r.status == "DOWN" ? "Node is unavailable" : "Invalid arguments")
                      << std::endl;
        }
    }

    void network(int timeout_ms = 30) {
        std::vector<zmq_pollitem_t> polls;
        for (const auto& [id, socket] : heads_) {
            (void)id;
            polls.push_back({socket->ptr, 0, ZMQ_POLLIN, 0});
        }
        if (polls.empty()) { Sleep(timeout_ms); return; }
        if (zmq_poll(polls.data(), static_cast<int>(polls.size()), timeout_ms) < 0)
            throw wire::error("zmq_poll");
        std::size_t index = 0;
        for (const auto& [id, socket] : heads_) {
            (void)id;
            if (polls[index++].revents & ZMQ_POLLIN) {
                wire::Reply r;
                if (!wire::decode(socket->recv(), r)) continue;
                if (waiting_ && r.serial == *waiting_) { answer_ = r; continue; }
                auto found = pending_.find(r.serial);
                if (found == pending_.end()) continue;
                print(found->second, r);
                pending_.erase(found);
            }
        }
    }

    void expire() {
        const auto now = Clock::now();
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (now < it->second.deadline) { ++it; continue; }
            print(it->second, {it->first, "DOWN", {}});
            it = pending_.erase(it);
        }
    }

    void reap() {
        for (auto& [id, node] : nodes_) {
            if (node.ended) continue;
            const DWORD result = WaitForSingleObject(node.process, 0);
            if (result == WAIT_OBJECT_0) {
                node.ended = true;
                std::cerr << "[controller] worker id=" << id << " pid=" << node.pid
                          << " exited\n";
            } else if (result == WAIT_FAILED) {
                std::cerr << "WaitForSingleObject: " << GetLastError() << '\n';
            }
        }
    }

    bool stop(Node& node) {
        if (!node.process) return true;
        DWORD result = WaitForSingleObject(node.process, 0);
        if (result == WAIT_TIMEOUT) {
            if (!SetEvent(node.stop_event))
                std::cerr << "SetEvent: " << GetLastError() << '\n';
            result = WaitForSingleObject(node.process, 1000);
            if (result == WAIT_TIMEOUT) {
                if (!TerminateProcess(node.process, 1))
                    std::cerr << "TerminateProcess: " << GetLastError() << '\n';
                result = WaitForSingleObject(node.process, 5000);
            }
        }
        if (!CloseHandle(node.process)) std::cerr << "CloseHandle(process): " << GetLastError() << '\n';
        if (!CloseHandle(node.stop_event)) std::cerr << "CloseHandle(event): " << GetLastError() << '\n';
        node.process = node.stop_event = nullptr;
        node.ended = true;
        return result == WAIT_OBJECT_0;
    }

    Node spawn(int id, const std::string& endpoint, int child,
               const std::string& child_endpoint) {
        const std::wstring event_name = L"Local\\OSLab678_" +
            std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(++generation_);
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, event_name.c_str());
        if (!event) throw win_error("CreateEventW");
        const std::wstring arguments = L"\"" + executable_ + L"\" " +
            std::to_wstring(id) + L" " + std::wstring(endpoint.begin(), endpoint.end()) +
            L" " + std::to_wstring(child) + L" " +
            std::wstring(child_endpoint.begin(), child_endpoint.end()) + L" " + event_name;
        std::vector<wchar_t> command(arguments.begin(), arguments.end());
        command.push_back(L'\0');
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(executable_.c_str(), command.data(), nullptr, nullptr,
                            TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
            const auto failure = win_error("CreateProcessW");
            CloseHandle(event);
            throw failure;
        }
        if (!CloseHandle(process.hThread))
            std::cerr << "CloseHandle(thread): " << GetLastError() << '\n';
        return {-1, -1, process.dwProcessId, process.hProcess, event, false, endpoint};
    }

    std::optional<wire::Reply> request(int id, const std::string& op,
                                       const std::string& a = {}, const std::string& b = {},
                                       int timeout_ms = 1800) {
        waiting_ = serial_++;
        answer_.reset();
        if (send(id, {*waiting_, op, id, a, b})) {
            const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
            while (!interrupted && !answer_ && Clock::now() < deadline) {
                network(); expire(); reap();
            }
        }
        auto result = answer_;
        waiting_.reset();
        answer_.reset();
        return result;
    }

    bool probe(int id, int timeout_ms = 1600) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        do {
            const auto r = request(id, "PING", {}, {}, 350);
            if (r && r->status == "OK") return true;
        } while (!interrupted && Clock::now() < deadline);
        return false;
    }

    bool link(int parent, int child, const std::string& endpoint) {
        const auto r = request(parent, "LINK", std::to_string(child),
                               child == -1 ? "-" : endpoint);
        return r && r->status == "OK";
    }

    void create(int id, int parent) {
        if (id == -1) { std::cout << "Error: Invalid id\n"; return; }
        if (nodes_.count(id)) { std::cout << "Error: Already exists\n"; return; }
        if (parent != -1 && !nodes_.count(parent)) {
            std::cout << "Error: Parent not found\n"; return;
        }
        if (parent != -1 && !probe(parent)) {
            std::cout << "Error: Parent is unavailable\n"; return;
        }
        const int old = parent == -1 ? -1 : nodes_.at(parent).child;
        const std::string old_endpoint = old == -1 ? "-" : nodes_.at(old).endpoint;
        const bool old_alive = old != -1 && probe(old, 500);
        const std::string endpoint = available_endpoint();
        Node fresh;
        try {
            fresh = spawn(id, endpoint, old, old_endpoint);
            if (parent == -1) heads_[id] = connect(endpoint);
            else if (!link(parent, id, endpoint)) {
                link(parent, old, old_endpoint);
                stop(fresh);
                std::cout << "Error: Parent is unavailable\n";
                return;
            }
            fresh.parent = parent;
            fresh.child = old;
            nodes_[id] = fresh;
            if (parent != -1) {
                nodes_.at(parent).child = id;
                if (old != -1) nodes_.at(old).parent = id;
            }
            if (!probe(id) || (old_alive && !probe(old))) {
                if (parent == -1) heads_.erase(id);
                else {
                    nodes_.at(parent).child = old;
                    if (old != -1) nodes_.at(old).parent = parent;
                    link(parent, old, old_endpoint);
                }
                stop(nodes_.at(id));
                nodes_.erase(id);
                std::cout << "Error: Creation failed\n";
                return;
            }
            std::cout << "Ok: " << fresh.pid << std::endl;
        } catch (const std::exception& e) {
            if (nodes_.count(id)) { stop(nodes_.at(id)); nodes_.erase(id); }
            else stop(fresh);
            std::cout << "Error: " << e.what() << std::endl;
        }
    }

    void remove(int id) {
        const auto found = nodes_.find(id);
        if (found == nodes_.end()) { std::cout << "Error: Not found\n"; return; }
        if (!probe(id)) { std::cout << "Error: Node is unavailable\n"; return; }
        const int parent = found->second.parent, child = found->second.child;
        const std::string endpoint = found->second.endpoint;
        const std::string child_endpoint = child == -1 ? "-" : nodes_.at(child).endpoint;
        const bool child_alive = child != -1 && probe(child, 500);
        try {
            if (parent == -1) {
                auto next = child == -1 ? nullptr : connect(child_endpoint);
                heads_.erase(id);
                if (child != -1) heads_[child] = std::move(next);
            } else if (!link(parent, child, child_endpoint)) {
                link(parent, id, endpoint);
                std::cout << "Error: Node is unavailable\n";
                return;
            }
            if (parent != -1) nodes_.at(parent).child = child;
            if (child != -1) nodes_.at(child).parent = parent;
            if (child_alive && !probe(child)) {
                if (parent == -1) { heads_.erase(child); heads_[id] = connect(endpoint); }
                else { link(parent, id, endpoint); nodes_.at(parent).child = id; }
                nodes_.at(child).parent = id;
                std::cout << "Error: Reconnection failed\n";
                return;
            }
            if (!stop(nodes_.at(id))) {
                std::cout << "Error: Cannot terminate process\n";
                return;
            }
            nodes_.erase(id);
            std::cout << "Ok" << std::endl;
        } catch (const std::exception& e) {
            std::cout << "Error: " << e.what() << std::endl;
        }
    }

    void dispatch(int id, char kind, const std::string& key = {},
                  const std::string& value = {}) {
        if (!nodes_.count(id)) {
            if (kind == 'P') std::cout << "Error: Not found\n";
            else std::cout << "Error:" << id << ": Not found\n";
            return;
        }
        const auto request_id = serial_++;
        const Pending p{kind, id, key, Clock::now() + std::chrono::milliseconds(2600)};
        const std::string op = kind == 'P' ? "PING" : kind == 'G' ? "GET" : "SET";
        if (!send(id, {request_id, op, id, key, value})) print(p, {request_id, "DOWN", {}});
        else pending_[request_id] = p;
    }

    void drain() {
        while (!interrupted && !pending_.empty()) { network(); expire(); reap(); }
    }

    void command(const std::string& line) {
        std::istringstream input(line);
        std::vector<std::string> tokens;
        for (std::string word; input >> word;) tokens.push_back(word);
        if (tokens.empty()) return;
        if (tokens[0] == "quit" || tokens[0] == "exit") { quit_ = true; return; }
        int id = 0;
        if (tokens[0] == "create" && tokens.size() == 3 && wire::number(tokens[1], id)) {
            int parent = 0;
            if (wire::number(tokens[2], parent)) { drain(); create(id, parent); return; }
        } else if (tokens[0] == "remove" && tokens.size() == 2 && wire::number(tokens[1], id)) {
            drain(); remove(id); return;
        } else if (tokens[0] == "ping" && tokens.size() == 2 && wire::number(tokens[1], id)) {
            dispatch(id, 'P'); return;
        } else if (tokens[0] == "exec" &&
                   (tokens.size() == 3 || tokens.size() == 4) && wire::number(tokens[1], id)) {
            if (!wire::key(tokens[2])) {
                std::cout << "Error:" << id << ": Invalid key\n"; return;
            }
            if (tokens.size() == 3) { dispatch(id, 'G', tokens[2]); return; }
            std::int64_t value = 0;
            if (!wire::number(tokens[3], value)) {
                std::cout << "Error:" << id << ": Invalid value\n"; return;
            }
            dispatch(id, 'S', tokens[2], std::to_string(value)); return;
        }
        std::cout << "Error: Invalid command\n";
    }

public:
    Controller() {
        auto owner = std::make_unique<std::shared_ptr<Input>>(input_);
        HANDLE thread = CreateThread(nullptr, 0, read_console, owner.get(), 0, nullptr);
        if (!thread) throw win_error("CreateThread");
        owner.release();
        if (!CloseHandle(thread))
            std::cerr << "CloseHandle(input thread): " << GetLastError() << '\n';
    }

    ~Controller() {
        for (auto& [id, node] : nodes_) { (void)id; stop(node); }
        heads_.clear();
    }

    void run() {
        std::cerr << "[controller pid=" << GetCurrentProcessId() << "] started\n";
        while (!interrupted) {
            network();
            while (!quit_) {
                std::string line;
                {
                    std::lock_guard<std::mutex> lock(input_->mutex);
                    if (input_->lines.empty()) break;
                    line = std::move(input_->lines.front());
                    input_->lines.pop_front();
                }
                command(line);
            }
            expire(); reap();
            bool empty = false;
            { std::lock_guard<std::mutex> lock(input_->mutex); empty = input_->lines.empty(); }
            if ((quit_ || (input_->eof && empty)) && pending_.empty()) break;
        }
        std::cerr << "[controller pid=" << GetCurrentProcessId() << "] shutting down\n";
    }
};

} // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    if (!SetConsoleCtrlHandler(on_console_event, TRUE)) {
        std::cerr << "SetConsoleCtrlHandler: " << GetLastError() << '\n';
        return 1;
    }
    try { Controller().run(); }
    catch (const std::exception& e) {
        std::cerr << "controller fatal: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
