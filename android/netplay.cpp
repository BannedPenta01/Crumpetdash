#include "netplay.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ui {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint16_t kPort = 47811;        // the one fixed port: everyone listens here
constexpr int kInputEveryMs = 33;        // ~30 pad updates a second
constexpr int kJoinEveryMs = 250;
constexpr int kAnnounceEveryMs = 600;    // a host says its room is open this often
constexpr int kRoomFreshMs = 2500;       // an announcement older than this is gone
constexpr int kSearchMs = 2200;          // quick-match listen before becoming host
constexpr int kLinkTimeoutMs = 4000;

// Every packet is little-endian on the wire because both ends are Android on arm64.
struct WireInput {
    char magic[4] = {'S', 'L', 'M', '1'};
    uint8_t kind = 1;
    uint8_t seq = 0;
    uint16_t buttons = 0;
    uint8_t lx = 0x80, ly = 0x80, cx = 0x80, cy = 0x80, tl = 0, tr = 0;
} __attribute__((packed));
static_assert(sizeof(WireInput) == 14, "wire input layout");

long long ms_since(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}

PadState centred() {
    PadState p;
    p.connected = true;
    p.stick_x = p.stick_y = p.cstick_x = p.cstick_y = 0x80;
    return p;
}

bool same_nonce(const char* s, uint32_t nonce) {
    char want[9];
    std::snprintf(want, sizeof(want), "%08X", nonce);
    return std::strncmp(s, want, 8) == 0;
}

// `port` 0 asks the kernel for an ephemeral port; the fixed port is used for the socket
// that answers broadcasts. SO_REUSEPORT lets the two sockets of a quick match coexist on
// one device during the test, and does no harm on two phones (distinct addresses).
int open_socket(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#endif
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(fd, (sockaddr*)&a, sizeof(a)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// This phone's IPv4 address, for the Host page: the Wi-Fi one (or the first that is not
// loopback), so a room screen can show where it is.
bool local_ipv4(char* out, size_t n) {
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return false;
    bool found = false;
    for (ifaddrs* p = list; p && !found; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
        const sockaddr_in* a = (const sockaddr_in*)p->ifa_addr;
        char buf[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &a->sin_addr, buf, sizeof(buf))) continue;
        std::snprintf(out, n, "%s", buf);
        found = true;
    }
    freeifaddrs(list);
    return found;
}

}  // namespace

NetPlay::~NetPlay() { close_sockets(); }

void NetPlay::set_detail(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(m_detail, sizeof(m_detail), fmt, ap);
    va_end(ap);
}

void NetPlay::close_sockets() {
    if (m_listen >= 0) {
        ::close(m_listen);
        m_listen = -1;
    }
    if (m_probe >= 0) {
        ::close(m_probe);
        m_probe = -1;
    }
}

void NetPlay::leave() {
    close_sockets();
    m_state = NetState::Idle;
    m_page = NetPage::Main;
    m_pressed = 0;
    m_host = false;
    m_quick = false;
    m_browsing = false;
    m_room_nonce = 0;
    m_room_count = 0;
    m_ip[0] = 0;
    m_remote_valid = false;
    m_remote = PadState{};
    set_detail("Play on the same Wi-Fi. Both phones: title screen.");
    std::snprintf(m_hint, sizeof(m_hint), "Quick Match finds a game, or starts one.");
}

void NetPlay::open_panel() {
    // Reopen where the user left off: tapping NET while a room is being hosted (or
    // browsed for) must not dump them on the main page with the other page's status
    // text still showing.
    m_open = true;
    m_pressed = 0;
}
void NetPlay::show_main_page() {
    m_open = true;
    m_pressed = 0;
    m_page = NetPage::Main;
    if (m_state == NetState::Hosting) {
        set_detail("Your room is open. Waiting for another phone...");
        std::snprintf(m_hint, sizeof(m_hint), "Same Wi-Fi; the host drives menus.");
    } else if (m_state == NetState::Searching) {
        set_detail("Looking for a nearby game...");
        std::snprintf(m_hint, sizeof(m_hint), "Starts a game if none answers.");
    }
}
void NetPlay::close_panel() { m_open = false; m_pressed = 0; }
void NetPlay::set_pressed(int code) { m_pressed = code; }
void NetPlay::toggle_panel() {
    if (m_open) {
        close_panel();
    } else {
        open_panel();
    }
}

void NetPlay::open_host_page() {
    m_open = true;
    m_page = NetPage::Host;
    if (m_state == NetState::Connected) return;
    if (m_state != NetState::Hosting) {
        leave();
        m_open = true;
        m_page = NetPage::Host;
        start_listen(false);
    }
}

void NetPlay::open_join_page() {
    m_open = true;
    m_page = NetPage::Join;
    if (m_state == NetState::Connected) return;
    if (!m_browsing) {
        leave();
        m_open = true;
        m_page = NetPage::Join;
        start_browse();
    }
}

void NetPlay::quick_match() {
    leave();
    m_open = true;
    m_page = NetPage::Main;
    start_joiner(true);
}

void NetPlay::start_listen(bool quick) {
    close_sockets();
    m_quick = quick;
    m_browsing = false;
    m_listen = open_socket(kPort);
    if (m_listen < 0) {
        fail("Could not open UDP port %u. Another app may be using it.", kPort);
        return;
    }
    m_state = NetState::Hosting;
    m_host = true;
    m_remote_valid = false;
    m_started = Clock::now();
    m_last_recv = m_started;
    m_last_announce = m_started - std::chrono::seconds(1);
    m_nonce = (uint32_t)(Clock::now().time_since_epoch().count() ^ (long long)::getpid() ^ 0x484F5354u);
    m_ip[0] = 0;
    local_ipv4(m_ip, sizeof(m_ip));
    set_detail("Your room is open. Waiting for another phone...");
    std::snprintf(m_hint, sizeof(m_hint), "Same Wi-Fi; the host drives menus.");
}

// The Join page's browser: one socket on the fixed port, which is where hosts
// broadcast their announcements. No probe is needed until a room is picked.
void NetPlay::start_browse() {
    close_sockets();
    m_browsing = true;
    m_quick = false;
    m_host = false;
    m_remote_valid = false;
    m_room_count = 0;
    m_room_nonce = 0;
    m_nonce = (uint32_t)(Clock::now().time_since_epoch().count() ^ (long long)::getpid());
    m_listen = open_socket(kPort);
    if (m_listen < 0) {
        fail("Could not open UDP port %u. Another app may be using it.", kPort);
        return;
    }
    m_state = NetState::Searching;
    m_started = Clock::now();
    m_deadline = m_started;
    m_last_recv = m_started;
    set_detail("Looking for open rooms on your Wi-Fi...");
    std::snprintf(m_hint, sizeof(m_hint), "Tap a room to join it.");
}

// Joiners keep two sockets while searching: an ephemeral one that broadcasts the probe and
// receives the answer, and one on the fixed port. The fixed one is what lets two phones
// that both tapped Quick Match hear each other; the ephemeral one is what keeps their two
// sessions apart once they are linked.
void NetPlay::start_joiner(bool quick) {
    close_sockets();
    m_quick = quick;
    m_browsing = false;
    m_probe = open_socket(0);
    if (m_probe < 0) {
        fail("Could not open a local UDP socket.");
        return;
    }
    m_listen = open_socket(kPort);  // optional: discovery still works without it
    m_state = NetState::Searching;
    m_host = false;
    m_remote_valid = false;
    m_nonce = (uint32_t)(Clock::now().time_since_epoch().count() ^ (long long)::getpid());
    m_started = Clock::now();
    m_deadline = m_started + std::chrono::milliseconds(kSearchMs);
    m_last_send = m_started - std::chrono::seconds(1);
    m_last_recv = m_started;
    set_detail("Looking for a nearby game...");
    std::snprintf(m_hint, sizeof(m_hint), "Starts a game if none answers.");
}

void NetPlay::select_room(int index) {
    if (!m_browsing || index < 0 || index >= m_room_count) return;
    const Room& r = m_rooms[index];
    m_room_nonce = r.nonce;
    char msg[48];
    const int n = std::snprintf(msg, sizeof(msg), "SLAM1J %08X %08X", m_nonce, r.nonce);
    if (m_listen >= 0) sendto(m_listen, msg, (size_t)n, 0, (sockaddr*)&r.addr, sizeof(r.addr));
    m_state = NetState::Searching;
    m_deadline = Clock::now() + std::chrono::milliseconds(kLinkTimeoutMs);
    set_detail("Joining room %08X...", r.nonce);
    std::snprintf(m_hint, sizeof(m_hint), "Waiting for the other phone.");
}

void NetPlay::refresh_rooms() {
    if (m_browsing) m_room_count = 0;  // the list fills again from the next announcements
    else open_join_page();
}

void NetPlay::fail(const char* fmt, ...) {
    char msg[128];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    close_sockets();
    m_state = NetState::Error;
    m_host = false;
    m_browsing = false;
    std::snprintf(m_detail, sizeof(m_detail), "%s", msg);
    std::snprintf(m_hint, sizeof(m_hint), "Tap Quick Match to retry.");
    m_open = true;
}

bool NetPlay::linked(bool host, const sockaddr_in& peer, Clock::time_point now) {
    m_peer = peer;
    m_state = NetState::Connected;
    m_host = host;
    m_browsing = false;
    m_room_nonce = 0;
    m_remote = centred();
    m_remote_valid = true;
    m_last_recv = now;
    m_last_send = now;
    m_page = NetPage::Main;
    m_pressed = 0;
    m_open = false;  // get out of the way: the match is live
    set_detail(host ? "Connected. You are player 1." : "Connected. You are player 2.");
    std::snprintf(m_hint, sizeof(m_hint), "Tap NET to leave.");
    return true;
}

void NetPlay::send_join() {
    char msg[32];
    const int n = std::snprintf(msg, sizeof(msg), "SLAM1J %08X", m_nonce);
    sockaddr_in b{};
    b.sin_family = AF_INET;
    b.sin_port = htons(kPort);
    b.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(m_probe, msg, (size_t)n, 0, (sockaddr*)&b, sizeof(b));
    b.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(m_probe, msg, (size_t)n, 0, (sockaddr*)&b, sizeof(b));
}

// A host's room announcement, so the Join page can list it. Broadcast and loopback from
// the fixed-port socket, which is also the one the joiner's answer comes back to.
void NetPlay::send_announce() {
    if (m_listen < 0) return;
    char msg[32];
    const int n = std::snprintf(msg, sizeof(msg), "SLAM1H %08X", m_nonce);
    sockaddr_in b{};
    b.sin_family = AF_INET;
    b.sin_port = htons(kPort);
    b.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(m_listen, msg, (size_t)n, 0, (sockaddr*)&b, sizeof(b));
    b.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(m_listen, msg, (size_t)n, 0, (sockaddr*)&b, sizeof(b));
}

void NetPlay::send_input(const PadState& p) {
    WireInput w;
    w.seq = m_seq++;
    w.buttons = p.buttons;
    w.lx = p.stick_x;
    w.ly = p.stick_y;
    w.cx = p.cstick_x;
    w.cy = p.cstick_y;
    w.tl = p.trig_l;
    w.tr = p.trig_r;
    // The linked socket is whichever half of the search survived: the fixed port for a
    // host, the ephemeral probe socket for a joiner (the fixed one for a browsed room).
    const int fd = m_probe >= 0 ? m_probe : m_listen;
    sendto(fd, &w, sizeof(w), 0, (sockaddr*)&m_peer, sizeof(m_peer));
}

void NetPlay::prune_rooms(Clock::time_point now) {
    int keep = 0;
    for (int i = 0; i < m_room_count; i++) {
        if (ms_since(m_rooms[i].seen) > kRoomFreshMs) continue;
        m_rooms[keep++] = m_rooms[i];
    }
    m_room_count = keep;
    (void)now;
}

bool NetPlay::recv_one(int fd, Clock::time_point now) {
    uint8_t buf[256];
    sockaddr_in from{};
    socklen_t flen = sizeof(from);
    const ssize_t n = recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT, (sockaddr*)&from, &flen);
    if (n <= 0) return false;

    if ((size_t)n >= sizeof(WireInput)) {
        WireInput w;
        std::memcpy(&w, buf, sizeof(w));
        // Only a real input packet is consumed here; discovery text can also be this long,
        // so a wrong magic falls through to the text path below.
        if (std::memcmp(w.magic, "SLM1", 4) == 0) {
            if (w.kind == 1 && m_state == NetState::Connected &&
                from.sin_addr.s_addr == m_peer.sin_addr.s_addr) {
                m_remote.connected = true;
                m_remote.buttons = w.buttons;
                m_remote.stick_x = w.lx;
                m_remote.stick_y = w.ly;
                m_remote.cstick_x = w.cx;
                m_remote.cstick_y = w.cy;
                m_remote.trig_l = w.tl;
                m_remote.trig_r = w.tr;
                m_remote_valid = true;
                m_last_recv = now;
            }
            return true;
        }
    }

    // Discovery is text, so the two peers can introduce themselves without a handshake
    // state machine on each side.
    const size_t len = (size_t)n < sizeof(buf) - 1 ? (size_t)n : sizeof(buf) - 1;
    buf[len] = 0;
    const char* text = (const char*)buf;

    // A room announcement: a host on the Wi-Fi with its room open. The Join page keeps
    // them in a short list; anywhere else it is ignored.
    if (std::strncmp(text, "SLAM1H ", 7) == 0) {
        const uint32_t nonce = (uint32_t)std::strtoul(text + 7, nullptr, 16);
        if (m_browsing && nonce != m_nonce) {
            int slot = -1;
            for (int i = 0; i < m_room_count; i++)
                if (m_rooms[i].nonce == nonce) { slot = i; break; }
            if (slot < 0 && m_room_count < kNetRooms) slot = m_room_count++;
            if (slot >= 0) {
                m_rooms[slot].nonce = nonce;
                m_rooms[slot].addr = from;
                m_rooms[slot].addr.sin_port = htons(kPort);
                m_rooms[slot].seen = now;
            }
        }
        return true;
    }

    // The answer to our probe: we are the joining phone. Keep the socket the answer came
    // in on and drop the other half of the search.
    if (m_state == NetState::Searching && std::strncmp(text, "SLAM1A ", 7) == 0 &&
        same_nonce(text + 7, m_nonce)) {
        if (fd == m_probe) {
            if (m_listen >= 0) {
                ::close(m_listen);
                m_listen = -1;
            }
        } else if (m_probe >= 0) {
            ::close(m_probe);
            m_probe = -1;
        }
        return linked(false, from, now);
    }

    // A probe from a phone that wants to play. It names this room when it came from the
    // Join page ("SLAM1J <joiner> <host>") and no room when it was a Quick Match
    // broadcast. A host answers its own name; so does the lower of two nonces when both
    // phones tapped Quick Match and neither was listening yet.
    if (std::strncmp(text, "SLAM1J ", 7) == 0 &&
        (m_state == NetState::Hosting || m_state == NetState::Searching)) {
        const char* p = text + 7;
        char* end = nullptr;
        const uint32_t other = (uint32_t)std::strtoul(p, &end, 16);
        uint32_t wanted = 0;
        if (end && *end) wanted = (uint32_t)std::strtoul(end, nullptr, 16);
        if (other == m_nonce) return true;  // our own broadcast, echoed by the network
        if (wanted && wanted != m_nonce) return true;  // addressed to another room
        if (m_state == NetState::Searching && !wanted && m_nonce > other) return true;  // they host
        char reply[32];
        const int rn = std::snprintf(reply, sizeof(reply), "SLAM1A %08X", other);
        const int reply_fd = m_listen >= 0 ? m_listen : fd;
        sendto(reply_fd, reply, (size_t)rn, 0, (sockaddr*)&from, sizeof(from));
        if (m_probe >= 0) {
            ::close(m_probe);
            m_probe = -1;
        }
        if (m_listen < 0) m_listen = fd;
        return linked(true, from, now);
    }
    return true;
}

void NetPlay::tick(const PadState& local) {
    if (m_state == NetState::Idle || m_state == NetState::Error) return;

    const auto now = Clock::now();
    if (m_state == NetState::Searching) {
        if (m_browsing) {
            prune_rooms(now);
            const int n = m_room_count;
            // The status line belongs to the Join page; on any other page it would
            // describe a screen the user is not looking at (the overlap bug this fixes).
            if (m_page == NetPage::Join && m_room_nonce == 0) {
                if (n > 0) set_detail("%d room%s found. Tap one to join.", n, n == 1 ? "" : "s");
                else set_detail("Looking for open rooms on your Wi-Fi...");
            } else if (m_room_nonce != 0 && now >= m_deadline) {
                // The room stopped answering: back to the list rather than a dead wait.
                m_room_nonce = 0;
                if (m_page == NetPage::Join) {
                    set_detail("No answer from that room. Still looking...");
                    std::snprintf(m_hint, sizeof(m_hint), "Tap a room to join it.");
                }
            }
        } else {
            if (ms_since(m_last_send) >= kJoinEveryMs) {
                send_join();
                m_last_send = now;
            }
            if (now >= m_deadline) {
                if (!m_quick) {
                    fail("No host answered. Ask them to tap Host, then join again.");
                    return;
                }
                // Nobody answered: keep the fixed-port socket and become the host on it.
                if (m_probe >= 0) {
                    ::close(m_probe);
                    m_probe = -1;
                }
                if (m_listen < 0) m_listen = open_socket(kPort);
                if (m_listen < 0) {
                    fail("Could not listen on UDP port %u.", kPort);
                    return;
                }
                m_state = NetState::Hosting;
                m_host = true;
                m_started = now;
                m_last_recv = now;
                set_detail("Your room is open. Waiting for another phone...");
                std::snprintf(m_hint, sizeof(m_hint), "Same Wi-Fi; the host drives menus.");
            }
        }
    } else if (m_state == NetState::Hosting) {
        if (ms_since(m_last_announce) >= kAnnounceEveryMs) {
            send_announce();
            m_last_announce = now;
        }
    } else if (m_state == NetState::Connected && ms_since(m_last_send) >= kInputEveryMs) {
        send_input(local);
        m_last_send = now;
    }

    // Drain the datagrams that arrived since the last tick, from both sockets while a
    // search still owns two of them.
    for (int i = 0; i < 32; i++) {
        bool got = false;
        if (m_probe >= 0) got = recv_one(m_probe, now) || got;
        if (m_listen >= 0) got = recv_one(m_listen, now) || got;
        if (!got) break;
    }

    if (m_state == NetState::Connected && ms_since(m_last_recv) > kLinkTimeoutMs)
        fail("Link lost. The other phone stopped answering.");
}

bool NetPlay::remote(PadState& out) const {
    if (!m_remote_valid) return false;
    out = m_remote;
    return true;
}

void NetPlay::view(NetView& out) const {
    out.open = m_open;
    out.connected = m_state == NetState::Connected;
    out.host = m_host;
    out.state = m_state;
    out.page = m_page;
    out.pressed = m_pressed;
    out.rooms = m_room_count;
    for (int i = 0; i < m_room_count; i++)
        std::snprintf(out.room_label[i], sizeof(out.room_label[i]), "ROOM %08X", m_rooms[i].nonce);
    if ((m_page == NetPage::Host || m_state == NetState::Hosting) && m_ip[0])
        std::snprintf(out.address, sizeof(out.address), "This phone: %s:%u", m_ip, (unsigned)kPort);
    else
        out.address[0] = 0;
    std::snprintf(out.title, sizeof(out.title), "%s",
                  m_page == NetPage::Host ? "HOST A GAME"
                  : m_page == NetPage::Join ? "JOIN A GAME" : "NET PLAY");
    std::snprintf(out.detail, sizeof(out.detail), "%s", m_detail);
    std::snprintf(out.hint, sizeof(out.hint), "%s", m_hint);
}

}  // namespace ui
