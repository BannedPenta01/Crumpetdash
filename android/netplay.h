// A small LAN netplay session for the phone frontend.
//
// The panel has three pages: the main one (Quick Match, Host, Join, Leave), a Host page
// that is a room screen (the room stays open while you look at it, with this phone's
// address on it), and a Join page that lists the rooms found on the Wi-Fi and joins the
// one tapped. Quick Match is the one-tap path: it listens for another phone for a
// couple of seconds and, finding none, becomes the host.
//
// Both phones then exchange one pad state per tick over UDP and each simulates player
// one and player two. The host's pad drives player one (and therefore also the menus,
// so both phones walk the same list); the joining phone's pad drives player two.
//
// This is a delay-based link: there is no rollback here yet. Rollback needs a full guest
// snapshot (CPU, RAM, hardware counters, OS threads) taken every frame and a resimulation
// path for the GX/audio side, which this runtime does not expose. The protocol leaves
// room for it (sequence number and a latest-input slot), but do not call this rollback.
#pragma once
#include <chrono>
#include <cstdint>
#include <netinet/in.h>

#include "hw/pad.h"
#include "ui_layout.h"

namespace ui {

enum class NetState : uint8_t { Idle, Searching, Hosting, Connected, Error };


// Everything the overlay needs to draw, copied out so the drawing code never touches the
// socket or its lock.
struct NetView {
    bool open = false;
    bool connected = false;
    bool host = false;
    NetState state = NetState::Idle;
    NetPage page = NetPage::Main;
    char title[48] = "NET PLAY";
    char detail[128] = "Play on the same Wi-Fi. Both phones: title screen.";
    char hint[128] = "Quick Match finds a game, or starts one.";
    char address[40] = "";  // this phone's IPv4 and port, on the Host page
    int rooms = 0;
    char room_label[kNetRooms][32] = {};
    // The control under the finger right now, for press feedback: 0 none, 1 Quick
    // Match, 2 Host, 3 Join, 4 Leave, 5 Close, 6 Refresh, 7 Back, 10+i a room row.
    int pressed = 0;
};

class NetPlay {
public:
    NetPlay() = default;
    ~NetPlay();
    NetPlay(const NetPlay&) = delete;
    NetPlay& operator=(const NetPlay&) = delete;

    // Non-blocking: sends and receives at most a handful of datagrams.
    void tick(const PadState& local);

    void open_panel();   // reopen on the page that was left (Main unless Host/Join was up)
    void show_main_page();  // back to the main page, keeping any session running
    void close_panel();
    void toggle_panel();
    void set_pressed(int code);  // the control under the finger, for press feedback
    void quick_match();  // join if a host answers, otherwise host
    // The Host page: a room screen. Starts hosting if no session is running.
    void open_host_page();
    // The Join page: a room browser. Starts listening for host announcements.
    void open_join_page();
    void select_room(int index);  // join the room the Join page lists at index
    void refresh_rooms();         // clear the Join page's list and listen again
    void leave();

    bool is_open() const { return m_open; }
    NetPage page() const { return m_page; }
    bool connected() const { return m_state == NetState::Connected; }
    bool is_host() const { return m_host; }
    // The newest pad the other phone sent. False until the first packet arrives.
    bool remote(PadState& out) const;

    void view(NetView& out) const;

private:
    struct Room {
        uint32_t nonce = 0;
        sockaddr_in addr{};
        std::chrono::steady_clock::time_point seen{};
    };

    void start_listen(bool quick);
    void start_browse();
    void start_joiner(bool quick);
    void close_sockets();
    bool recv_one(int fd, std::chrono::steady_clock::time_point now);
    bool linked(bool host, const struct sockaddr_in& peer,
                std::chrono::steady_clock::time_point now);
    void send_join();
    void send_announce();
    void send_input(const PadState& p);
    void prune_rooms(std::chrono::steady_clock::time_point now);
    void fail(const char* fmt, ...);
    void set_detail(const char* fmt, ...);

    // Two sockets while searching: the fixed port answers other phones' probes (and
    // receives host announcements), and the ephemeral probe socket broadcasts and
    // receives the answer. A host keeps only the former, a joiner only the latter --
    // except in the Join page, where the fixed port is the browsing socket itself.
    int m_listen = -1;
    int m_probe = -1;
    NetState m_state = NetState::Idle;
    NetPage m_page = NetPage::Main;
    bool m_open = false;
    int m_pressed = 0;
    bool m_host = false;
    bool m_quick = false;
    bool m_browsing = false;  // Join page: the room list is live
    sockaddr_in m_peer{};
    uint32_t m_nonce = 0;
    uint32_t m_room_nonce = 0;  // the room the Join page is trying
    uint8_t m_seq = 0;
    PadState m_remote{};
    bool m_remote_valid = false;
    Room m_rooms[kNetRooms];
    int m_room_count = 0;

    std::chrono::steady_clock::time_point m_started{};
    std::chrono::steady_clock::time_point m_deadline{};
    std::chrono::steady_clock::time_point m_last_send{};
    std::chrono::steady_clock::time_point m_last_recv{};
    std::chrono::steady_clock::time_point m_last_announce{};
    char m_ip[INET_ADDRSTRLEN] = "";
    char m_detail[128] = "Play on the same Wi-Fi. Both phones: title screen.";
    char m_hint[128] = "Quick Match finds a game, or starts one.";
};

}  // namespace ui
