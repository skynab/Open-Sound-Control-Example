// osc_server.cpp - FLTK GUI OSC server.
//
// Mirrors python/osc_server.py: green banner, editable bind address,
// editable Freq/Gain/LFO push sliders that rename the matching client
// sliders, theremin push (with the client's on/off shown read-only as
// a green/red badge), action buttons, behaviour toggles, and a log.
//
// Build: needs FLTK (libfltk1.3-dev / brew install fltk / vcpkg fltk).
// The Makefile auto-detects fltk-config and reports a helpful error if
// it is not installed.

#include "osc.hpp"
#include "natnet.hpp"

#include <FL/Fl.H>
#include <FL/Fl_Window.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Round_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Float_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Value_Slider.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/fl_draw.H>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

// ---- Application state (shared across threads) ----------------------------
namespace {

struct AppState {
    std::mutex mtx;

    socket_t    sock      = OSC_INVALID_SOCKET;
    std::string bind_host = "127.0.0.1";
    uint16_t    bind_port = 9000;

    bool echo   = true;
    bool paused = false;

    bool        has_sender = false;
    sockaddr_in last_sender{};
    std::string last_sender_str = "(none)";
    uint64_t    total_received  = 0;

    // Theremin on/off mirrored from the client.
    std::string therm_on_str = "-";

    // Editable display names for the three core sliders.
    std::string name_freq = "Frequency";
    std::string name_gain = "Gain";
    std::string name_lfo  = "LFO";

    // Pending UI updates that the FLTK main thread should drain.
    std::deque<std::string> pending_log;     // lines to append to the log
    bool stats_dirty = true;                 // last sender / received count
    bool therm_dirty = true;                 // therm_on_str changed

    // ---- NatNet streaming + mapping ---------------------------------
    // Latest rigid-body position written by the natnet thread; the FLTK
    // tick drains it and maps onto the theremin push sliders.
    bool        have_natnet_pos = false;
    int         natnet_id = 0;
    float       natnet_x = 0.0f, natnet_y = 0.0f, natnet_z = 0.0f;
    bool        natnet_pos_dirty = false;    // updates the "latest" label
};

std::atomic<bool> g_running{true};
AppState g_st;

// ---- FLTK widgets (created in main, accessed from main thread) ------------
Fl_Window*       w_window           = nullptr;
Fl_Input*        w_host_input       = nullptr;
Fl_Input*        w_port_input       = nullptr;
Fl_Box*          w_bind_status      = nullptr;
Fl_Box*          w_last_sender      = nullptr;
Fl_Box*          w_total_received   = nullptr;
Fl_Input*        w_name_freq        = nullptr;
Fl_Input*        w_name_gain        = nullptr;
Fl_Input*        w_name_lfo         = nullptr;
Fl_Value_Slider* w_freq_slider      = nullptr;
Fl_Value_Slider* w_gain_slider      = nullptr;
Fl_Value_Slider* w_lfo_slider       = nullptr;
Fl_Box*          w_therm_badge      = nullptr;
Fl_Value_Slider* w_therm_pitch      = nullptr;
Fl_Value_Slider* w_therm_volume     = nullptr;
Fl_Check_Button* w_echo_check       = nullptr;
Fl_Check_Button* w_paused_check     = nullptr;
Fl_Text_Buffer*  w_log_buffer       = nullptr;
Fl_Text_Display* w_log_display      = nullptr;

// ---- NatNet UI ----
Fl_Input*        w_nn_server_ip     = nullptr;
Fl_Input*        w_nn_client_ip     = nullptr;
Fl_Round_Button* w_nn_multicast     = nullptr;
Fl_Round_Button* w_nn_unicast       = nullptr;
Fl_Button*       w_nn_connect       = nullptr;
Fl_Box*          w_nn_status        = nullptr;
Fl_Int_Input*    w_nn_rb_id         = nullptr;
Fl_Box*          w_nn_pos_label     = nullptr;
Fl_Choice*       w_nn_pitch_axis    = nullptr;
Fl_Float_Input*  w_nn_pitch_min     = nullptr;
Fl_Float_Input*  w_nn_pitch_max     = nullptr;
Fl_Choice*       w_nn_volume_axis   = nullptr;
Fl_Float_Input*  w_nn_volume_min    = nullptr;
Fl_Float_Input*  w_nn_volume_max    = nullptr;
natnet::Client   g_natnet;

// ---- Dark theme -----------------------------------------------------------
// Repaints FLTK's default palette to a dark scheme. Widgets that use the
// default colours pick this up automatically; the few widgets with
// hardcoded colours (badges, banner) are set explicitly later.
void apply_dark_theme() {
    Fl::scheme("gtk+");
    Fl::background (40,  40,  40);            // #282828 window / frame bg
    Fl::background2(30,  30,  30);            // #1E1E1E input / log bg
    Fl::foreground (220, 220, 220);           // #DCDCDC text

    // Auto-computed shading is poor on a dark base, so set the LIGHT/DARK
    // ladder explicitly. Buttons, sliders, and frames use these.
    Fl::set_color(FL_LIGHT3,  72,  72,  72);
    Fl::set_color(FL_LIGHT2,  60,  60,  60);
    Fl::set_color(FL_LIGHT1,  50,  50,  50);
    Fl::set_color(FL_DARK1,   28,  28,  28);
    Fl::set_color(FL_DARK2,   18,  18,  18);
    Fl::set_color(FL_DARK3,   10,  10,  10);
    Fl::set_color(FL_INACTIVE_COLOR, 130, 130, 130);
    Fl::set_color(FL_SELECTION_COLOR, 38, 79, 120);   // #264F78
}

// ---- Helpers --------------------------------------------------------------
void log_line(const std::string& s) {
    std::lock_guard<std::mutex> lk(g_st.mtx);
    g_st.pending_log.push_back(s);
    while (g_st.pending_log.size() > 500) g_st.pending_log.pop_front();
}

void log_line_locked_already(const std::string& s) {
    g_st.pending_log.push_back(s);
    while (g_st.pending_log.size() > 500) g_st.pending_log.pop_front();
}

template <class Arg>
void push_to_sender(const std::string& addr, const Arg& arg) {
    socket_t sock; sockaddr_in dst; bool has; std::string sstr;
    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        sock = g_st.sock;
        has  = g_st.has_sender;
        if (has) { dst = g_st.last_sender; sstr = g_st.last_sender_str; }
    }
    if (sock == OSC_INVALID_SOCKET) {
        log_line("!  no socket bound");
        return;
    }
    if (!has) {
        log_line("!  no client yet to push '" + addr + "' to");
        return;
    }
    osc::MessageBuilder b(addr); b.add(arg);
    auto pkt = b.build();
    ::sendto(sock, reinterpret_cast<const char*>(pkt.data()),
             static_cast<int>(pkt.size()), 0,
             reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    std::ostringstream s;
    s << "-> " << sstr << "  " << addr << "  ";
    if constexpr (std::is_same_v<Arg, std::string>) s << "\"" << arg << "\"";
    else if constexpr (std::is_same_v<Arg, bool>)   s << (arg ? "true" : "false");
    else                                            s << arg;
    log_line(s.str());
}

bool do_rebind(const std::string& host, uint16_t port) {
    socket_t old_sock;
    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        old_sock = g_st.sock;
        g_st.sock = OSC_INVALID_SOCKET;
    }
    if (old_sock != OSC_INVALID_SOCKET) osc_close_socket(old_sock);

    socket_t new_sock = OSC_INVALID_SOCKET;
    std::string err;
    try {
        new_sock = osc::make_udp_socket();
        osc::bind_udp(new_sock, host, port);
        osc::set_recv_timeout_ms(new_sock, 200);
    } catch (const std::exception& e) {
        if (new_sock != OSC_INVALID_SOCKET) { osc_close_socket(new_sock); new_sock = OSC_INVALID_SOCKET; }
        err = e.what();
    }

    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        g_st.sock = new_sock;
        if (new_sock != OSC_INVALID_SOCKET) {
            g_st.bind_host = host;
            g_st.bind_port = port;
            log_line_locked_already("[server] bound to " + host + ":" +
                                    std::to_string(port));
            return true;
        }
        log_line_locked_already("!  bind " + host + ":" +
                                std::to_string(port) + " failed: " + err);
        return false;
    }
}

// ---- Receive thread -------------------------------------------------------
void recv_loop() {
    std::vector<uint8_t> buf(65535);
    while (g_running) {
        socket_t sock; bool paused_now, echo_now;
        {
            std::lock_guard<std::mutex> lk(g_st.mtx);
            sock        = g_st.sock;
            paused_now  = g_st.paused;
            echo_now    = g_st.echo;
        }
        if (sock == OSC_INVALID_SOCKET) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            continue;
        }

        sockaddr_in src{};
        socklen_t_compat slen = sizeof(src);
        int n = ::recvfrom(sock, reinterpret_cast<char*>(buf.data()),
                           static_cast<int>(buf.size()), 0,
                           reinterpret_cast<sockaddr*>(&src), &slen);
        if (n <= 0) continue;
        if (paused_now) continue;

        try {
            osc::Message m = osc::decode(buf.data(), static_cast<size_t>(n));
            char ip[64] = {0};
            inet_ntop(AF_INET, &src.sin_addr, ip, sizeof(ip));
            std::ostringstream sender;
            sender << ip << ":" << ntohs(src.sin_port);

            // Format args for the log
            std::ostringstream argstr;
            for (size_t i = 0; i < m.args.size(); ++i) {
                if (i) argstr << ", ";
                const auto& a = m.args[i];
                if      (auto p = std::get_if<int32_t>(&a))     argstr << *p << "i";
                else if (auto p = std::get_if<float>(&a))       argstr << *p << "f";
                else if (auto p = std::get_if<std::string>(&a)) argstr << '"' << *p << '"';
                else if (auto p = std::get_if<bool>(&a))        argstr << (*p ? "true" : "false");
                else if (auto p = std::get_if<osc::Blob>(&a))   argstr << "<blob " << p->size() << "B>";
            }

            {
                std::lock_guard<std::mutex> lk(g_st.mtx);
                g_st.last_sender     = src;
                g_st.has_sender      = true;
                g_st.last_sender_str = sender.str();
                g_st.total_received++;
                g_st.stats_dirty = true;
                if (m.address == "/theremin/on" && !m.args.empty()) {
                    if (auto p = std::get_if<bool>(&m.args[0])) {
                        g_st.therm_on_str = *p ? "ON" : "OFF";
                        g_st.therm_dirty = true;
                    }
                }
                log_line_locked_already("<- " + sender.str() + "  " +
                                        m.address + "  " + argstr.str());
            }

            // Echo back
            if (echo_now && m.address.rfind("/ack", 0) != 0) {
                osc::MessageBuilder b("/ack" + m.address);
                for (const auto& a : m.args) {
                    if      (auto p = std::get_if<int32_t>(&a))     b.add(*p);
                    else if (auto p = std::get_if<float>(&a))       b.add(*p);
                    else if (auto p = std::get_if<std::string>(&a)) b.add(*p);
                    else if (auto p = std::get_if<bool>(&a))        b.add(*p);
                    else if (auto p = std::get_if<osc::Blob>(&a))   b.add(*p);
                }
                auto reply = b.build();
                ::sendto(sock, reinterpret_cast<const char*>(reply.data()),
                         static_cast<int>(reply.size()), 0,
                         reinterpret_cast<sockaddr*>(&src), sizeof(src));
            }
        } catch (const std::exception& e) {
            log_line(std::string("!  decode error: ") + e.what());
        }
    }
}

// ---- FLTK callbacks -------------------------------------------------------
void rebind_cb(Fl_Widget*, void*) {
    const char* host = w_host_input->value();
    int port = std::atoi(w_port_input->value());
    if (port < 0 || port > 65535) {
        w_bind_status->copy_label("invalid port");
        return;
    }
    bool ok = do_rebind(host ? host : "127.0.0.1",
                        static_cast<uint16_t>(port));
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s",
                  ok ? "bound" : "BIND FAILED");
    w_bind_status->copy_label(buf);
}

void name_freq_cb(Fl_Widget*, void*) {
    std::string s = w_name_freq->value();
    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        if (g_st.name_freq == s) return;
        g_st.name_freq = s;
    }
    push_to_sender<std::string>("/server/rename/freq", s);
}
void name_gain_cb(Fl_Widget*, void*) {
    std::string s = w_name_gain->value();
    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        if (g_st.name_gain == s) return;
        g_st.name_gain = s;
    }
    push_to_sender<std::string>("/server/rename/gain", s);
}
void name_lfo_cb(Fl_Widget*, void*) {
    std::string s = w_name_lfo->value();
    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        if (g_st.name_lfo == s) return;
        g_st.name_lfo = s;
    }
    push_to_sender<std::string>("/server/rename/lfo", s);
}

void freq_cb(Fl_Widget*, void*)   { push_to_sender<float>("/server/freq",
                                       static_cast<float>(w_freq_slider->value())); }
void gain_cb(Fl_Widget*, void*)   { push_to_sender<float>("/server/gain",
                                       static_cast<float>(w_gain_slider->value())); }
void lfo_cb(Fl_Widget*, void*)    { push_to_sender<float>("/server/lfo",
                                       static_cast<float>(w_lfo_slider->value())); }
void therm_pitch_cb(Fl_Widget*, void*) {
    push_to_sender<float>("/server/theremin/pitch",
                          static_cast<float>(w_therm_pitch->value()));
}
void therm_volume_cb(Fl_Widget*, void*) {
    push_to_sender<float>("/server/theremin/volume",
                          static_cast<float>(w_therm_volume->value()));
}

void btn_play_cb (Fl_Widget*, void*) { push_to_sender<bool>("/server/transport/play", true); }
void btn_stop_cb (Fl_Widget*, void*) { push_to_sender<bool>("/server/transport/stop", true); }
void btn_ping_cb (Fl_Widget*, void*) { push_to_sender<bool>("/server/ping", true); }
void btn_announce_cb(Fl_Widget*, void*) {
    push_to_sender<std::string>("/server/announce", "hello from server");
}

void echo_cb(Fl_Widget*, void*) {
    std::lock_guard<std::mutex> lk(g_st.mtx);
    g_st.echo = (w_echo_check->value() != 0);
    log_line_locked_already(std::string("[server] echo ") +
                            (g_st.echo ? "ON" : "OFF"));
}
void paused_cb(Fl_Widget*, void*) {
    std::lock_guard<std::mutex> lk(g_st.mtx);
    g_st.paused = (w_paused_check->value() != 0);
    log_line_locked_already(std::string("[server] paused ") +
                            (g_st.paused ? "ON" : "OFF"));
}
void clear_log_cb(Fl_Widget*, void*) {
    w_log_buffer->text("");
}

// ---- NatNet helpers -------------------------------------------------------

// Linear map with clamping; handles inverted ranges.
static float natnet_map(float v, float in_min, float in_max,
                        float out_min, float out_max) {
    if (in_max == in_min) return out_min;
    float t = (v - in_min) / (in_max - in_min);
    if (t < 0.0f) t = 0.0f;
    else if (t > 1.0f) t = 1.0f;
    return out_min + t * (out_max - out_min);
}

static float natnet_safe_atof(const char* s, float fallback) {
    if (!s || !*s) return fallback;
    char* end = nullptr;
    float v = std::strtof(s, &end);
    return (end == s) ? fallback : v;
}

// Listener invoked by the natnet receive thread. We just stash the
// latest position; the main thread maps and applies it inside tick_cb
// (so widgets and the theremin push-sliders are only touched from FLTK).
static void natnet_rb_cb(int id, float x, float y, float z) {
    int target = std::atoi(w_nn_rb_id ? w_nn_rb_id->value() : "1");
    if (id != target) return;
    std::lock_guard<std::mutex> lk(g_st.mtx);
    g_st.have_natnet_pos = true;
    g_st.natnet_id = id;
    g_st.natnet_x  = x;
    g_st.natnet_y  = y;
    g_st.natnet_z  = z;
    g_st.natnet_pos_dirty = true;
}

static void natnet_disconnect_ui() {
    g_natnet.stop();
    if (w_nn_status)  w_nn_status->copy_label("not connected");
    if (w_nn_connect) w_nn_connect->copy_label("Connect");
    log_line("[natnet] disconnected");
}

static void natnet_connect_cb(Fl_Widget*, void*) {
    if (g_natnet.running()) {
        natnet_disconnect_ui();
        return;
    }
    g_natnet.set_server_address(w_nn_server_ip->value());
    g_natnet.set_client_address(w_nn_client_ip->value());
    g_natnet.set_use_multicast(w_nn_multicast->value() != 0);
    g_natnet.set_rigid_body_listener(natnet_rb_cb);
    if (!g_natnet.start()) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "FAILED: %s",
                      g_natnet.last_error().c_str());
        w_nn_status->copy_label(buf);
        log_line(std::string("!  natnet connect failed: ") +
                 g_natnet.last_error());
        return;
    }
    char buf[200];
    std::snprintf(buf, sizeof(buf),
                  "connected (%s) server=%s client=%s",
                  w_nn_multicast->value() ? "multicast" : "unicast",
                  w_nn_server_ip->value(), w_nn_client_ip->value());
    w_nn_status->copy_label(buf);
    w_nn_connect->copy_label("Disconnect");
    log_line(buf);
}

// Move the push-sliders for /server/theremin/{pitch,volume} to the
// values implied by the latest NatNet rigid body. Doing the assignment
// via the slider widget fires its callback, which calls push_to_sender,
// so the OSC packet goes out automatically.
static void apply_natnet_to_theremin() {
    bool have; int id; float x, y, z; bool dirty;
    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        have  = g_st.have_natnet_pos;
        id    = g_st.natnet_id;
        x = g_st.natnet_x; y = g_st.natnet_y; z = g_st.natnet_z;
        dirty = g_st.natnet_pos_dirty; g_st.natnet_pos_dirty = false;
    }
    if (!have) return;

    auto axis_value = [&](const Fl_Choice* c) {
        // Choice text is "X", "Y", or "Z".
        const char* lbl = c ? c->text() : "X";
        if (!lbl || !*lbl) return x;
        switch (lbl[0]) {
            case 'X': return x;
            case 'Y': return y;
            case 'Z': return z;
            default:  return x;
        }
    };

    float pitch_in = axis_value(w_nn_pitch_axis);
    float vol_in   = axis_value(w_nn_volume_axis);
    float pmin = natnet_safe_atof(w_nn_pitch_min->value(),  -1.0f);
    float pmax = natnet_safe_atof(w_nn_pitch_max->value(),   1.0f);
    float vmin = natnet_safe_atof(w_nn_volume_min->value(), -1.0f);
    float vmax = natnet_safe_atof(w_nn_volume_max->value(),  1.0f);

    float pitch  = natnet_map(pitch_in, pmin, pmax,   80.0f, 2000.0f);
    float volume = natnet_map(vol_in,   vmin, vmax,    0.0f,    1.0f);

    // Move the push sliders. Fl_Value_Slider::value(x) updates the
    // visual position but does NOT fire its callback (same Tk-quirk we
    // hit on the Python side), so we explicitly push.
    w_therm_pitch->value(pitch);
    w_therm_volume->value(volume);
    push_to_sender<float>("/server/theremin/pitch",  pitch);
    push_to_sender<float>("/server/theremin/volume", volume);

    if (dirty && w_nn_pos_label) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "latest position (id=%d): X=%+.3f  Y=%+.3f  Z=%+.3f  m",
                      id, x, y, z);
        w_nn_pos_label->copy_label(buf);
    }
}

// Periodic main-thread tick: drain the pending log and refresh status.
void tick_cb(void*) {
    std::vector<std::string> lines;
    bool stats_dirty = false, therm_dirty = false;
    std::string sender_str, therm_str;
    uint64_t total = 0;

    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        if (!g_st.pending_log.empty()) {
            lines.assign(g_st.pending_log.begin(), g_st.pending_log.end());
            g_st.pending_log.clear();
        }
        stats_dirty = g_st.stats_dirty; g_st.stats_dirty = false;
        therm_dirty = g_st.therm_dirty; g_st.therm_dirty = false;
        sender_str = g_st.last_sender_str;
        total = g_st.total_received;
        therm_str = g_st.therm_on_str;
    }

    for (const auto& l : lines) {
        w_log_buffer->append(l.c_str());
        w_log_buffer->append("\n");
    }
    if (!lines.empty()) {
        w_log_display->scroll(w_log_buffer->length(), 0);
    }
    if (stats_dirty) {
        w_last_sender->copy_label(sender_str.c_str());
        char tbuf[32]; std::snprintf(tbuf, sizeof(tbuf), "%llu",
                                     static_cast<unsigned long long>(total));
        w_total_received->copy_label(tbuf);
    }
    if (therm_dirty) {
        w_therm_badge->copy_label(therm_str.c_str());
        if (therm_str == "ON") {
            w_therm_badge->color(fl_rgb_color(46, 125, 50));   // green
            w_therm_badge->labelcolor(FL_WHITE);
        } else if (therm_str == "OFF") {
            w_therm_badge->color(fl_rgb_color(198, 40, 40));   // red
            w_therm_badge->labelcolor(FL_WHITE);
        } else {
            w_therm_badge->color(fl_rgb_color(70, 70, 70));    // dark-neutral
            w_therm_badge->labelcolor(FL_WHITE);
        }
        w_therm_badge->redraw();
    }

    // Apply latest NatNet rigid-body position (if any) to the theremin
    // push sliders + push it over OSC.
    apply_natnet_to_theremin();

    // Periodic NatNet visibility: every ~2s while connected, log how
    // many packets / frames / rigid bodies have arrived. If the
    // multicast join "succeeded" but the kernel isn't actually routing
    // anything, this surfaces the silent failure mode the user hit.
    {
        static auto last_log  = std::chrono::steady_clock::now();
        static uint64_t last_pkts = 0, last_frames = 0, last_rbs = 0;
        if (g_natnet.running()) {
            auto now = std::chrono::steady_clock::now();
            if (now - last_log >= std::chrono::seconds(2)) {
                uint64_t p = g_natnet.packets_received();
                uint64_t f = g_natnet.frames_received();
                uint64_t r = g_natnet.rigid_bodies_received();
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "[natnet] +%llu pkts / +%llu frames / +%llu rigid bodies (last 2s)",
                              static_cast<unsigned long long>(p - last_pkts),
                              static_cast<unsigned long long>(f - last_frames),
                              static_cast<unsigned long long>(r - last_rbs));
                log_line(buf);
                if (p == last_pkts) {
                    log_line("[natnet] no datagrams arriving -- check Motive's "
                             "streaming interface and your firewall.");
                }
                last_pkts = p; last_frames = f; last_rbs = r;
                last_log = now;
            }
        } else {
            // Keep stats anchored so a fresh connect starts at a clean delta.
            last_pkts = last_frames = last_rbs = 0;
            last_log  = std::chrono::steady_clock::now();
        }
    }

    Fl::repeat_timeout(0.05, tick_cb);
}
} // namespace

// ---- main -----------------------------------------------------------------
int main(int argc, char** argv) {
    std::string host = (argc > 1) ? argv[1] : "127.0.0.1";
    uint16_t    port = (argc > 2) ? static_cast<uint16_t>(std::atoi(argv[2])) : 9000;
    g_st.bind_host = host;
    g_st.bind_port = port;

    Fl::lock();   // enable thread-safe widget access (we drain via timer)
    apply_dark_theme();

    const int W = 680, H = 980;
    w_window = new Fl_Window(W, H, "OSC Server");

    int y = 0;

    // ---- Banner ----
    auto* banner = new Fl_Box(0, y, W, 44, "OSC  SERVER");
    banner->box(FL_FLAT_BOX);
    banner->color(fl_rgb_color(46, 125, 50));   // #2E7D32
    banner->labelcolor(FL_WHITE);
    banner->labelsize(18);
    banner->labelfont(FL_HELVETICA_BOLD);
    y += 54;

    // ---- Bind address ----
    auto* bind_grp = new Fl_Group(10, y, W-20, 70, "Bind address");
    bind_grp->box(FL_ENGRAVED_FRAME);
    bind_grp->align(FL_ALIGN_TOP_LEFT);
    {
        new Fl_Box(20, y+18, 36, 24, "Host:");
        w_host_input = new Fl_Input(60, y+18, 140, 24);
        w_host_input->value(host.c_str());
        new Fl_Box(210, y+18, 36, 24, "Port:");
        w_port_input = new Fl_Input(250, y+18, 64, 24);
        w_port_input->value(std::to_string(port).c_str());
        auto* rb = new Fl_Button(324, y+18, 70, 24, "Rebind");
        rb->callback(rebind_cb);
        w_bind_status = new Fl_Box(404, y+18, W-424, 24, "(starting)");
        w_bind_status->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    }
    bind_grp->end();
    y += 80;

    // ---- Stats line ----
    new Fl_Box(20, y, 90, 22, "Last sender:");
    w_last_sender = new Fl_Box(110, y, 200, 22, "(none)");
    w_last_sender->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    new Fl_Box(330, y, 80, 22, "Received:");
    w_total_received = new Fl_Box(410, y, 100, 22, "0");
    w_total_received->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    y += 42;   // leave breathing room before the next section

    // ---- Sliders frame (Frequency / Gain / LFO with editable names) ----
    auto* sliders_grp = new Fl_Group(10, y, W-20, 130,
                                     "Sliders (push to last-seen sender)");
    sliders_grp->box(FL_ENGRAVED_FRAME);
    sliders_grp->align(FL_ALIGN_TOP_LEFT);
    {
        const int LX = 20, LW = 110, SX = 140, SW = W - 160;
        // Frequency
        w_name_freq = new Fl_Input(LX, y+12, LW, 24);
        w_name_freq->value("Frequency");
        w_name_freq->callback(name_freq_cb);
        w_name_freq->when(FL_WHEN_ENTER_KEY | FL_WHEN_RELEASE);
        w_freq_slider = new Fl_Value_Slider(SX, y+12, SW, 24);
        w_freq_slider->type(FL_HOR_NICE_SLIDER);
        w_freq_slider->bounds(20, 2000);
        w_freq_slider->value(440.0);
        w_freq_slider->callback(freq_cb);
        // Gain
        w_name_gain = new Fl_Input(LX, y+44, LW, 24);
        w_name_gain->value("Gain");
        w_name_gain->callback(name_gain_cb);
        w_name_gain->when(FL_WHEN_ENTER_KEY | FL_WHEN_RELEASE);
        w_gain_slider = new Fl_Value_Slider(SX, y+44, SW, 24);
        w_gain_slider->type(FL_HOR_NICE_SLIDER);
        w_gain_slider->bounds(0, 1);
        w_gain_slider->value(0.5);
        w_gain_slider->callback(gain_cb);
        // LFO
        w_name_lfo = new Fl_Input(LX, y+76, LW, 24);
        w_name_lfo->value("LFO");
        w_name_lfo->callback(name_lfo_cb);
        w_name_lfo->when(FL_WHEN_ENTER_KEY | FL_WHEN_RELEASE);
        w_lfo_slider = new Fl_Value_Slider(SX, y+76, SW, 24);
        w_lfo_slider->type(FL_HOR_NICE_SLIDER);
        w_lfo_slider->bounds(0, 1);
        w_lfo_slider->value(0.0);
        w_lfo_slider->callback(lfo_cb);
    }
    sliders_grp->end();
    y += 140;

    // ---- Theremin frame ----
    auto* therm_grp = new Fl_Group(10, y, W-20, 120,
                                   "Theremin (push to last-seen sender)");
    therm_grp->box(FL_ENGRAVED_FRAME);
    therm_grp->align(FL_ALIGN_TOP_LEFT);
    {
        // On/Off badge (read-only mirror of the client's switch).
        new Fl_Box(20, y+12, 130, 24, "On/Off (client-side):");
        w_therm_badge = new Fl_Box(150, y+12, 50, 24, "-");
        w_therm_badge->box(FL_FLAT_BOX);
        w_therm_badge->color(fl_rgb_color(70, 70, 70));   // dark-neutral
        w_therm_badge->labelcolor(FL_WHITE);
        w_therm_badge->labelfont(FL_HELVETICA_BOLD);
        // Pitch / Volume push sliders
        const int LX = 20, LW = 110, SX = 140, SW = W - 160;
        new Fl_Box(LX, y+44, LW, 24, "Pitch");
        w_therm_pitch = new Fl_Value_Slider(SX, y+44, SW, 24);
        w_therm_pitch->type(FL_HOR_NICE_SLIDER);
        w_therm_pitch->bounds(80, 2000);
        w_therm_pitch->value(440.0);
        w_therm_pitch->callback(therm_pitch_cb);
        new Fl_Box(LX, y+76, LW, 24, "Volume");
        w_therm_volume = new Fl_Value_Slider(SX, y+76, SW, 24);
        w_therm_volume->type(FL_HOR_NICE_SLIDER);
        w_therm_volume->bounds(0, 1);
        w_therm_volume->value(0.5);
        w_therm_volume->callback(therm_volume_cb);
    }
    therm_grp->end();
    y += 130;

    // ---- Buttons ----
    auto* btn_grp = new Fl_Group(10, y, W-20, 50, "Buttons");
    btn_grp->box(FL_ENGRAVED_FRAME);
    btn_grp->align(FL_ALIGN_TOP_LEFT);
    {
        int bx = 20;
        auto* b1 = new Fl_Button(bx, y+10, 130, 28, "Tell client: Play"); bx += 140;
        b1->callback(btn_play_cb);
        auto* b2 = new Fl_Button(bx, y+10, 130, 28, "Tell client: Stop"); bx += 140;
        b2->callback(btn_stop_cb);
        auto* b3 = new Fl_Button(bx, y+10, 70, 28, "Ping");               bx += 80;
        b3->callback(btn_ping_cb);
        auto* b4 = new Fl_Button(bx, y+10, 90, 28, "Announce");
        b4->callback(btn_announce_cb);
    }
    btn_grp->end();
    y += 60;

    // ---- Behaviour ----
    auto* beh_grp = new Fl_Group(10, y, W-20, 50, "Behaviour");
    beh_grp->box(FL_ENGRAVED_FRAME);
    beh_grp->align(FL_ALIGN_TOP_LEFT);
    {
        w_echo_check = new Fl_Check_Button(20, y+12, 220, 24,
                                           "Echo  (reply with /ack<address>)");
        w_echo_check->value(1);
        w_echo_check->callback(echo_cb);
        w_paused_check = new Fl_Check_Button(260, y+12, 200, 24,
                                             "Pause  (drop incoming)");
        w_paused_check->callback(paused_cb);
        auto* clr = new Fl_Button(W-110, y+10, 80, 28, "Clear log");
        clr->callback(clear_log_cb);
    }
    beh_grp->end();
    y += 60;

    // ---- NatNet streaming -----------------------------------------
    auto* nn_grp = new Fl_Group(10, y, W-20, 90,
                                "NatNet streaming (OptiTrack Motive)");
    nn_grp->box(FL_ENGRAVED_FRAME);
    nn_grp->align(FL_ALIGN_TOP_LEFT);
    {
        new Fl_Box(20, y+14, 70, 24, "Server IP:");
        w_nn_server_ip = new Fl_Input(95, y+14, 110, 24);
        w_nn_server_ip->value("127.0.0.1");
        new Fl_Box(215, y+14, 70, 24, "Client IP:");
        w_nn_client_ip = new Fl_Input(290, y+14, 110, 24);
        w_nn_client_ip->value("127.0.0.1");
        // Multicast / Unicast as a radio pair (mutually exclusive).
        w_nn_multicast = new Fl_Round_Button(410, y+14, 90, 24, "Multicast");
        w_nn_multicast->type(FL_RADIO_BUTTON);
        w_nn_multicast->set();
        w_nn_unicast   = new Fl_Round_Button(505, y+14, 80, 24, "Unicast");
        w_nn_unicast->type(FL_RADIO_BUTTON);

        w_nn_connect = new Fl_Button(20, y+46, 100, 28, "Connect");
        w_nn_connect->callback(natnet_connect_cb);
        w_nn_status  = new Fl_Box(125, y+46, W-145, 28, "not connected");
        w_nn_status->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    }
    nn_grp->end();
    y += 100;

    // ---- NatNet -> Theremin mapping --------------------------------
    auto* mp_grp = new Fl_Group(10, y, W-20, 100,
        "NatNet -> Theremin mapping (rigid body XYZ -> Pitch / Volume)");
    mp_grp->box(FL_ENGRAVED_FRAME);
    mp_grp->align(FL_ALIGN_TOP_LEFT);
    {
        new Fl_Box(20, y+12, 90, 22, "Rigid body ID:");
        w_nn_rb_id = new Fl_Int_Input(115, y+12, 60, 22);
        w_nn_rb_id->value("1");
        w_nn_pos_label = new Fl_Box(185, y+12, W-205, 22,
                                    "latest position: -");
        w_nn_pos_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

        // Pitch row
        new Fl_Box(20, y+42, 90, 22, "Pitch from");
        w_nn_pitch_axis = new Fl_Choice(115, y+42, 60, 22);
        w_nn_pitch_axis->add("X|Y|Z");
        w_nn_pitch_axis->value(1);     // default Y
        new Fl_Box(180, y+42, 50, 22, "range");
        w_nn_pitch_min = new Fl_Float_Input(225, y+42, 60, 22);
        w_nn_pitch_min->value("-1.0");
        new Fl_Box(285, y+42, 16, 22, "..");
        w_nn_pitch_max = new Fl_Float_Input(305, y+42, 60, 22);
        w_nn_pitch_max->value("1.0");
        new Fl_Box(370, y+42, 80, 22, "(meters)");

        // Volume row
        new Fl_Box(20, y+70, 90, 22, "Volume from");
        w_nn_volume_axis = new Fl_Choice(115, y+70, 60, 22);
        w_nn_volume_axis->add("X|Y|Z");
        w_nn_volume_axis->value(0);    // default X
        new Fl_Box(180, y+70, 50, 22, "range");
        w_nn_volume_min = new Fl_Float_Input(225, y+70, 60, 22);
        w_nn_volume_min->value("-1.0");
        new Fl_Box(285, y+70, 16, 22, "..");
        w_nn_volume_max = new Fl_Float_Input(305, y+70, 60, 22);
        w_nn_volume_max->value("1.0");
        new Fl_Box(370, y+70, 80, 22, "(meters)");
    }
    mp_grp->end();
    y += 110;

    // ---- Log ----
    auto* log_grp = new Fl_Group(10, y, W-20, H-y-10,
                                 "Log  (-> sent  /  <- received)");
    log_grp->box(FL_ENGRAVED_FRAME);
    log_grp->align(FL_ALIGN_TOP_LEFT);
    {
        w_log_buffer = new Fl_Text_Buffer();
        w_log_display = new Fl_Text_Display(20, y+12, W-40, H-y-30);
        w_log_display->buffer(w_log_buffer);
        w_log_display->textfont(FL_COURIER);
        w_log_display->textsize(12);
    }
    log_grp->end();

    w_window->end();
    w_window->resizable(log_grp);
    w_window->show(argc, argv);

    // Initial bind + start network thread + start UI tick
    do_rebind(host, port);
    std::thread rcv(recv_loop);
    Fl::add_timeout(0.05, tick_cb);

    int rc = Fl::run();

    // Shutdown
    g_running = false;
    g_natnet.stop();
    {
        std::lock_guard<std::mutex> lk(g_st.mtx);
        if (g_st.sock != OSC_INVALID_SOCKET) {
            osc_close_socket(g_st.sock);
            g_st.sock = OSC_INVALID_SOCKET;
        }
    }
    if (rcv.joinable()) rcv.join();
    osc::platform_shutdown();
    return rc;
}
