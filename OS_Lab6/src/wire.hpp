#pragma once

#include <zmq.h>

#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

namespace wire {

template <class T> bool number(std::string_view text, T& value) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return !text.empty() && parsed.ec == std::errc{} &&
           parsed.ptr == text.data() + text.size();
}

inline bool key(std::string_view text) {
    if (text.empty()) return false;
    for (unsigned char ch : text) {
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9'))) return false;
    }
    return true;
}

struct Request {
    std::uint64_t serial = 0;
    std::string op;
    int target = 0;
    std::string a, b;
};

struct Reply {
    std::uint64_t serial = 0;
    std::string status, value;
};

inline std::string encode(const Request& r) {
    std::string out = std::to_string(r.serial) + " " + r.op + " " +
                      std::to_string(r.target);
    if (!r.a.empty()) out += " " + r.a;
    if (!r.b.empty()) out += " " + r.b;
    return out;
}

inline std::string encode(const Reply& r) {
    std::string out = std::to_string(r.serial) + " " + r.status;
    if (!r.value.empty()) out += " " + r.value;
    return out;
}

inline bool decode(const std::string& text, Request& r) {
    std::istringstream input(text);
    std::string serial, target, extra;
    if (!(input >> serial >> r.op >> target) || !number(serial, r.serial) ||
        !number(target, r.target)) return false;
    if (r.op == "PING") return !(input >> extra);
    if (r.op == "GET") return (input >> r.a) && !(input >> extra);
    if (r.op == "SET" || r.op == "LINK")
        return (input >> r.a >> r.b) && !(input >> extra);
    return false;
}

inline bool decode(const std::string& text, Reply& r) {
    std::istringstream input(text);
    std::string serial, extra;
    if (!(input >> serial >> r.status) || !number(serial, r.serial)) return false;
    if (input >> r.value) return !(input >> extra);
    return true;
}

inline std::runtime_error error(const char* operation) {
    return std::runtime_error(std::string(operation) + ": " + zmq_strerror(zmq_errno()));
}

struct Context {
    void* ptr = zmq_ctx_new();
    Context() { if (!ptr) throw error("zmq_ctx_new"); }
    ~Context() { if (ptr) zmq_ctx_term(ptr); }
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
};

struct Socket {
    void* ptr;
    Socket(Context& context, int type) : ptr(zmq_socket(context.ptr, type)) {
        if (!ptr) throw error("zmq_socket");
        const int linger = 0, timeout = 100, mandatory = 1;
        if (zmq_setsockopt(ptr, ZMQ_LINGER, &linger, sizeof(linger)) ||
            zmq_setsockopt(ptr, ZMQ_SNDTIMEO, &timeout, sizeof(timeout)) ||
            (type == ZMQ_ROUTER && zmq_setsockopt(ptr, ZMQ_ROUTER_MANDATORY,
                                                  &mandatory, sizeof(mandatory)))) {
            auto failure = error("zmq_setsockopt");
            zmq_close(ptr);
            throw failure;
        }
    }
    ~Socket() { zmq_close(ptr); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    void bind(const std::string& endpoint) {
        if (zmq_bind(ptr, endpoint.c_str())) throw error("zmq_bind");
    }
    void connect(const std::string& endpoint) {
        if (zmq_connect(ptr, endpoint.c_str())) throw error("zmq_connect");
    }
    bool send(const std::string& text) const {
        return zmq_send(ptr, text.data(), text.size(), 0) >= 0;
    }
    bool send_to(const std::string& identity, const std::string& text) const {
        return zmq_send(ptr, identity.data(), identity.size(), ZMQ_SNDMORE) >= 0 &&
               send(text);
    }
    std::string recv() const {
        zmq_msg_t message;
        if (zmq_msg_init(&message)) throw error("zmq_msg_init");
        if (zmq_msg_recv(&message, ptr, 0) < 0) {
            auto failure = error("zmq_msg_recv");
            zmq_msg_close(&message);
            throw failure;
        }
        std::string text(static_cast<char*>(zmq_msg_data(&message)), zmq_msg_size(&message));
        zmq_msg_close(&message);
        return text;
    }
};

} // namespace wire
