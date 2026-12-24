// natnet.hpp - Minimal OptiTrack NatNet receiver, just enough for the
// theremin's needs (extracting rigid body XYZ positions per frame).
//
// Mirrors python/natnet/ on the C++ side. Uses the same cross-platform
// UDP socket helpers from osc.hpp so it works on Windows / macOS /
// Linux without extra dependencies.
//
// Protocol notes (referenced from OptiTrack's PacketClient sample):
//  * Data port:    1511 UDP. Multicast group 239.255.42.99 by default.
//  * Frame packet: messageID = NAT_FRAMEOFDATA (7), 2-byte payload size,
//    then a NAT_FRAMEOFDATA payload laid out as:
//        Frame # (int32)
//        Markerset count + size hint (NatNet >= 4.1)  + markersets ...
//        Legacy Other Markers count + size hint + (x,y,z) floats ...
//        Rigid body count + size hint + per-rb { id, x,y,z, qx,qy,qz,qw,
//                                                error, params }
//        ...
//  * The "size hint" is a 4-byte total-size field present in every
//    section in NatNet 4.1+. We use it to skip everything before rigid
//    bodies; this client therefore targets Motive 3.x / NatNet 4.1+
//    (current versions). Older streams will produce no rigid-body
//    callbacks rather than crash.
//
// Usage:
//     natnet::Client c;
//     c.set_server_address("127.0.0.1");
//     c.set_client_address("127.0.0.1");
//     c.set_use_multicast(true);
//     c.set_rigid_body_listener([](int id, float x, float y, float z) {
//         ...
//     });
//     if (c.start()) { /* receiving */ }
//     c.stop();   // also called from the destructor

#pragma once

#include "osc.hpp"          // socket_t + cross-platform sockets / send helpers

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace natnet {

inline constexpr uint16_t DATA_PORT      = 1511;
inline constexpr uint16_t COMMAND_PORT   = 1510;
inline constexpr const char* MULTICAST_GROUP = "239.255.42.99";

inline constexpr uint16_t NAT_FRAMEOFDATA = 7;

class Client {
public:
    using RigidBodyListener =
        std::function<void(int id, float x, float y, float z)>;

    Client() = default;
    ~Client() { stop(); }

    void set_server_address(const std::string& ip) { server_ip_ = ip; }
    void set_client_address(const std::string& ip) { client_ip_ = ip; }
    void set_use_multicast(bool m)                 { multicast_ = m; }
    void set_rigid_body_listener(RigidBodyListener cb) {
        std::lock_guard<std::mutex> lk(cb_mtx_);
        listener_ = std::move(cb);
    }

    bool        running()    const { return running_.load(); }
    const std::string& last_error() const { return error_; }

    // Atomic counters the UI thread can poll for visibility into
    // whether data is actually arriving (the Motive multicast may join
    // OK but never deliver datagrams on misconfigured networks). All
    // monotonic since start().
    uint64_t packets_received()      const { return pkts_.load(); }
    uint64_t frames_received()       const { return frames_.load(); }
    uint64_t rigid_bodies_received() const { return rbs_.load();   }

    // Open the data socket (and join the multicast group if requested),
    // then spin up the receive thread. Returns true on success; on
    // failure last_error() has the reason.
    bool start() {
        if (running_.load()) return true;
        error_.clear();
        pkts_   = 0;
        frames_ = 0;
        rbs_    = 0;
        try {
            sock_ = osc::make_udp_socket();
        } catch (const std::exception& e) {
            error_ = std::string("socket(): ") + e.what();
            return false;
        }
        // Allow rapid restart and (on multicast) sharing the port with
        // other receivers (e.g. Motive's own loopback consumer).
        int yes = 1;
        ::setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR,
                     reinterpret_cast<const char*>(&yes), sizeof(yes));

        if (multicast_) {
            // Match the Python NatNetClient SDK exactly: join the
            // multicast group BEFORE binding, and bind to the local IP
            // (not INADDR_ANY). This ordering matters on Windows --
            // binding to INADDR_ANY first can cause the kernel to never
            // route the multicast group's packets to this socket even
            // though the join setsockopt() returns success.
            ip_mreq mreq{};
            mreq.imr_multiaddr.s_addr = ::inet_addr(MULTICAST_GROUP);
            mreq.imr_interface.s_addr = client_ip_.empty()
                ? htonl(INADDR_ANY)
                : ::inet_addr(client_ip_.c_str());
            if (::setsockopt(sock_, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                             reinterpret_cast<const char*>(&mreq),
                             sizeof(mreq)) != 0) {
                error_ = "join multicast " + std::string(MULTICAST_GROUP) +
                         " on interface " + (client_ip_.empty() ? "ANY" : client_ip_) +
                         " failed";
                close_();
                return false;
            }
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port   = htons(DATA_PORT);
            addr.sin_addr.s_addr = client_ip_.empty()
                ? htonl(INADDR_ANY)
                : ::inet_addr(client_ip_.c_str());
            if (::bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                error_ = "bind " + (client_ip_.empty() ? std::string("0.0.0.0") : client_ip_) +
                         ":" + std::to_string(DATA_PORT) + " failed";
                close_();
                return false;
            }
        } else {
            // Unicast: bind on an ephemeral port at the local IP, also
            // mirroring the Python SDK.
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port   = 0;
            addr.sin_addr.s_addr = client_ip_.empty()
                ? htonl(INADDR_ANY)
                : ::inet_addr(client_ip_.c_str());
            if (::bind(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                error_ = "bind unicast failed";
                close_();
                return false;
            }
        }

        // Set a recv timeout so the worker thread can poll running_.
        osc::set_recv_timeout_ms(sock_, 200);

        running_ = true;
        worker_ = std::thread([this]{ recv_loop(); });
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        close_();
        if (worker_.joinable()) worker_.join();
    }

private:
    // ---- Receive thread ---------------------------------------------------
    void recv_loop() {
        std::vector<uint8_t> buf(65535);
        while (running_.load()) {
            int n = ::recv(sock_, reinterpret_cast<char*>(buf.data()),
                           static_cast<int>(buf.size()), 0);
            if (n < 4) continue;
            pkts_.fetch_add(1, std::memory_order_relaxed);
            uint16_t msg_id = read_u16(&buf[0]);
            if (msg_id != NAT_FRAMEOFDATA) continue;
            frames_.fetch_add(1, std::memory_order_relaxed);
            parse_frame(&buf[4], static_cast<size_t>(n - 4));
        }
    }

    // Parse a NAT_FRAMEOFDATA payload (NatNet 4.1+). We don't care about
    // anything except rigid bodies; we use the "size hint" prefix that
    // every section carries in 4.1+ to skip past the markersets and the
    // legacy other-markers list in O(1).
    void parse_frame(const uint8_t* data, size_t size) {
        const uint8_t* p   = data;
        const uint8_t* end = data + size;

        if (!skip(p, end, 4)) return;            // frame number

        // Markerset section: count, size-hint, raw bytes (skipped).
        if (!skip_section(p, end)) return;
        // Legacy "other" markers section.
        if (!skip_section(p, end)) return;

        // Rigid bodies: count, size-hint, then per-rb 38 bytes.
        int32_t n = 0;
        if (!read_i32(p, end, n)) return;
        int32_t hint = 0;
        if (!read_i32(p, end, hint)) return;     // size hint of this section
        const uint8_t* rb_end = (hint > 0 && p + hint <= end)
                                ? (p + hint) : end;

        for (int32_t i = 0; i < n && p + 38 <= rb_end; ++i) {
            int32_t id = 0; std::memcpy(&id, p, 4); p += 4;
            float x, y, z, qx, qy, qz, qw, err;
            std::memcpy(&x,  p, 4); p += 4;
            std::memcpy(&y,  p, 4); p += 4;
            std::memcpy(&z,  p, 4); p += 4;
            std::memcpy(&qx, p, 4); p += 4;
            std::memcpy(&qy, p, 4); p += 4;
            std::memcpy(&qz, p, 4); p += 4;
            std::memcpy(&qw, p, 4); p += 4;
            std::memcpy(&err, p, 4); p += 4;
            int16_t params = 0;
            std::memcpy(&params, p, 2); p += 2;
            (void)qx; (void)qy; (void)qz; (void)qw;
            (void)err; (void)params;

            rbs_.fetch_add(1, std::memory_order_relaxed);
            RigidBodyListener cb_copy;
            {
                std::lock_guard<std::mutex> lk(cb_mtx_);
                cb_copy = listener_;
            }
            if (cb_copy) cb_copy(static_cast<int>(id), x, y, z);
        }
    }

    static bool skip(const uint8_t*& p, const uint8_t* end, size_t n) {
        if (p + n > end) return false;
        p += n;
        return true;
    }
    static bool read_i32(const uint8_t*& p, const uint8_t* end, int32_t& out) {
        if (p + 4 > end) return false;
        std::memcpy(&out, p, 4); p += 4;
        return true;
    }
    static uint16_t read_u16(const uint8_t* p) {
        uint16_t v; std::memcpy(&v, p, 2); return v;   // little-endian
    }
    // Skip a "section" that carries a (count, size-hint, payload-bytes)
    // header in NatNet 4.1+. Returns false on malformed data.
    static bool skip_section(const uint8_t*& p, const uint8_t* end) {
        int32_t count = 0;
        if (!read_i32(p, end, count)) return false;
        int32_t hint = 0;
        if (!read_i32(p, end, hint)) return false;
        if (hint < 0 || p + hint > end) return false;
        p += hint;
        return true;
    }

    void close_() {
        if (sock_ != OSC_INVALID_SOCKET) {
            osc_close_socket(sock_);
            sock_ = OSC_INVALID_SOCKET;
        }
    }

    std::string server_ip_ = "127.0.0.1";
    std::string client_ip_ = "127.0.0.1";
    bool        multicast_ = true;
    std::string error_;
    socket_t    sock_      = OSC_INVALID_SOCKET;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> pkts_{0}, frames_{0}, rbs_{0};
    std::thread worker_;
    mutable std::mutex cb_mtx_;
    RigidBodyListener listener_;
};

} // namespace natnet
