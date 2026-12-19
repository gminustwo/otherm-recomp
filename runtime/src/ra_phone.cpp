// RetroAchievements login from a phone (Options > Achievements > "Log in with your phone"). A
// controller and an on-screen keyboard are slow for a password, and a Steam Deck in Game Mode has no
// browser for ra_web_login.cpp's page: while the page shows its QR code, this computer serves a small
// login page on its local network. The phone's camera opens it, the player types the name and
// password there (the phone's own keyboard, its saved passwords), and they come to the game's thread,
// which logs in with them (Login(), achievements.cpp); only the token is kept.
// RetroAchievements has no way to approve a device from a phone (no device codes; its OAuth grants
// only reading the site's data), so the page is Other M Recompiled's own.
//
// The password doesn't cross the network as typed: the code's address carries, after "#", a one-time
// key (64 random bytes) that browsers never send; the page XORs the password (padded to 64 bytes)
// with it before sending it. One code, one try: whatever comes back, the next try needs the new code
// the menu then shows. The page is only at the code's random path, only while the menu shows the code
// (5 minutes at most), and gone once logged in. The log never has the account's name, the password
// or this computer's address.
//
// The code's address: this computer's on the home network. Not simply the one its route out uses -
// with a VPN connected that is the VPN's, which a phone cannot reach - but the best of its adapters':
// up, with a gateway, Wi-Fi or Ethernet, a home network's range (192.168.x.x first), not a VPN's or a
// virtual machine's (lanCandidates). Pressing the row again while the code is shown moves to the next
// address. The page listens on port 45371 each time (any free port if that one is taken): browsers
// keep saved logins by address and port, so a login saved once is offered the next time.
//
// Windows may ask the first time whether Other M Recompiled may use the network (its firewall): the menu says so.
// Tests (OTHERM_TEST_RA_LOCAL=1) serve it on 127.0.0.1 only: no firewall question.
// OTHERM_TEST_RA_PHONE=1 (tests) shows the code at start and logs the page's address with its
// key, for curl.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "achievements.h"
#include "achievements_internal.h"
#include "qrcodegen.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // (Windows has no SIGPIPE; macOS: SO_NOSIGPIPE on the socket instead)
#endif

namespace Achievements {
namespace {

#ifdef _WIN32
using Sock = SOCKET;
const Sock kNoSock = INVALID_SOCKET;
void closeSock(Sock s) { closesocket(s); }
#else
using Sock = int;
const Sock kNoSock = -1;
void closeSock(Sock s) { close(s); }
#endif

using Clock = std::chrono::steady_clock;
constexpr size_t kPadLen = 64;     // the one-time key: the longest password the page can send (bytes, UTF-8)
constexpr size_t kSecretLen = 16;  // the page's random path
constexpr int kCodeSecs = 300;     // a code works this long
constexpr int kUnseenSecs = 3;     // the menu not showing the page this long (closed, another tab): stopped
constexpr int kPagePort = 45371;   // the page's port, the same each time (taken: any)
constexpr int kLoginWaitSecs = 100;

std::mutex s_mu;
std::condition_variable s_cv;
PhoneLogin s_st;
bool s_running = false, s_stopReq = false, s_next = false;
Clock::time_point s_seen;  // when the menu last asked (PhoneLoginStatus)
// a login the phone sent, for the game's thread (PhoneLoginPoll), and its outcome (PhoneLoginResult)
bool s_pending = false, s_waiting = false, s_haveResult = false, s_resultOk = false;
std::string s_user, s_pass, s_resultText;

void setPhone(int state, const std::string* msg) {
    std::lock_guard lk(s_mu);
    s_st.state = state;
    if (msg) s_st.msg = *msg;
}

void wipe(std::string& s) {
    std::fill(s.begin(), s.end(), '\0');
    s.clear();
}

bool randomBytes(uint8_t* b, size_t n) {
    try {
        std::random_device rd;  // (the system's random numbers: rand_s, getrandom, arc4random)
        for (size_t i = 0; i < n; i += 4) {
            const unsigned v = rd();
            for (size_t k = 0; k < 4 && i + k < n; k++) b[i + k] = uint8_t(v >> (8 * k));
        }
        return true;
    } catch (...) {
        return false;
    }
}

std::string b64url(const uint8_t* b, size_t n) {  // (no padding: the page adds it back)
    static const char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        acc = acc << 8 | b[i], bits += 8;
        while (bits >= 6) bits -= 6, out += k[(acc >> bits) & 63];
    }
    if (bits) out += k[(acc << (6 - bits)) & 63];
    return out;
}

int hexv(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// A form field's value (application/x-www-form-urlencoded); false: not there
bool formField(const char* body, const char* name, std::string& out) {
    const size_t nl = strlen(name);
    for (const char* p = body; p && *p;) {
        const char* end = strchr(p, '&');
        if (!end) end = p + strlen(p);
        if (size_t(end - p) > nl && !strncmp(p, name, nl) && p[nl] == '=') {
            out.clear();
            for (const char* c = p + nl + 1; c < end && out.size() < 512; c++) {
                if (*c == '+') out += ' ';
                else if (*c == '%' && end - c >= 3 && hexv(c[1]) >= 0 && hexv(c[2]) >= 0)
                    out += char(hexv(c[1]) << 4 | hexv(c[2])), c += 2;
                else out += *c;
            }
            return true;
        }
        p = *end ? end + 1 : end;
    }
    return false;
}

std::string jsonStr(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') out += '\\', out += char(c);
        else if (c < 0x20) {
            char b[8];
            snprintf(b, sizeof b, "\\u%04x", c);
            out += b;
        } else out += char(c);
    }
    return out;
}

// The address this computer's route out uses (a UDP socket "connected" to an address no one has -
// 192.0.2.1, kept for documentation - sends nothing; it only picks the way). 0: none.
uint32_t routeIp() {
    const Sock s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == kNoSock) return 0;
    sockaddr_in a{}, me{};
    a.sin_family = AF_INET;
    a.sin_port = htons(9);
    a.sin_addr.s_addr = htonl(0xC0000201u);
    socklen_t ml = sizeof me;
    const bool ok = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 &&
                    getsockname(s, reinterpret_cast<sockaddr*>(&me), &ml) == 0;
    closeSock(s);
    return ok ? ntohl(me.sin_addr.s_addr) : 0;
}

bool usableIp(uint32_t ip) {  // (not none, loopback or self-assigned)
    return ip && ip >> 24 != 127 && ip >> 16 != 0xA9FE && ip >> 28 < 14;
}

int rangeScore(uint32_t ip) {  // home networks' ranges first; carrier / Tailscale's shared range last
    if (ip >> 16 == 0xC0A8) return 3;                   // 192.168.x.x
    if (ip >> 24 == 10 || ip >> 20 == 0xAC1) return 1;  // 10.x.x.x, 172.16-31.x.x
    if (ip >> 22 == (100u << 2 | 1)) return -2;         // 100.64-127.x.x
    return 0;
}

// A VPN's, a virtual machine's or another adapter a phone cannot reach through (its name or
// description, any case)
bool virtualAdapter(const char* name) {
    static const char* const k[] = {"vpn", "tap-", "tap ", "tun", "wintun", "wireguard", "nordlynx", "virtual",
                                    "hyper-v", "vethernet", "vmware", "virtualbox", "vbox", "loopback", "bluetooth",
                                    "zerotier", "tailscale", "hamachi", "docker", "wsl", "npcap", "pseudo"};
    std::string low = name ? name : "";
    for (char& ch : low) ch = char(ch >= 'A' && ch <= 'Z' ? ch | 0x20 : ch);
    for (const char* w : k)
        if (low.find(w) != std::string::npos) return true;
    return false;
}

struct Cand {
    uint32_t ip;
    int score;
};

void addCand(std::vector<Cand>& c, uint32_t ip, int score) {
    if (!usableIp(ip)) return;
    for (Cand& x : c)
        if (x.ip == ip) {
            x.score = std::max(x.score, score);
            return;
        }
    if (c.size() < 16) c.push_back({ip, score});
}

// This computer's addresses a phone on its network might reach, best first (see the top). Empty: no
// network.
std::vector<uint32_t> lanCandidates() {
    std::vector<Cand> c;
#ifdef _WIN32
    ULONG len = 16384;
    std::vector<uint8_t> buf;
    IP_ADAPTER_ADDRESSES* aa = nullptr;
    for (int tries = 0; tries < 3; tries++) {
        buf.assign(len, 0);
        aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        const ULONG r = GetAdaptersAddresses(AF_INET,
                                             GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                                 GAA_FLAG_SKIP_DNS_SERVER,
                                             nullptr, aa, &len);
        if (r == NO_ERROR) break;
        aa = nullptr;
        if (r != ERROR_BUFFER_OVERFLOW) break;
    }
    for (IP_ADAPTER_ADDRESSES* a = aa; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL ||
            a->IfType == IF_TYPE_PPP)
            continue;
        char name[256] = "", desc[256] = "";
        if (a->FriendlyName) WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, name, sizeof name, nullptr, nullptr);
        if (a->Description) WideCharToMultiByte(CP_UTF8, 0, a->Description, -1, desc, sizeof desc, nullptr, nullptr);
        const int score = (a->FirstGatewayAddress ? 4 : 0) +
                          (a->IfType == IF_TYPE_IEEE80211 || a->IfType == IF_TYPE_ETHERNET_CSMACD ? 2 : 0) -
                          (virtualAdapter(name) || virtualAdapter(desc) ? 8 : 0);
        for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            const uint32_t ip = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
            addCand(c, ip, score + rangeScore(ip));
        }
    }
#else
    ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) == 0) {
        static const char* const vprefix[] = {"tun", "tap", "wg", "utun", "ppp", "docker", "br-", "veth", "virbr",
                                              "vmnet", "vboxnet", "zt", "tailscale", "ipsec", "gif", "stf", "awdl",
                                              "llw", "bridge", "anpi", "nordlynx", "proton"};
        for (ifaddrs* i = ifs; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
                continue;
            const char* nm = i->ifa_name ? i->ifa_name : "";
            bool virt = (i->ifa_flags & IFF_POINTOPOINT) != 0;
            for (const char* p : vprefix)
                if (!strncmp(nm, p, strlen(p))) virt = true;
            const bool lan = !strncmp(nm, "wl", 2) || !strncmp(nm, "en", 2) || !strncmp(nm, "eth", 3);
            const uint32_t ip = ntohl(reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr);
            addCand(c, ip, (lan ? 2 : 0) - (virt ? 8 : 0) + rangeScore(ip));
        }
        freeifaddrs(ifs);
    }
#endif
    const uint32_t r = routeIp();  // (the way out: a tie-break, and the only one found if the lists gave none)
    for (Cand& x : c)
        if (x.ip == r) x.score += 1;
    if (c.empty()) addCand(c, r, 0);
    std::stable_sort(c.begin(), c.end(), [](const Cand& a, const Cand& b) { return a.score > b.score; });
    std::vector<uint32_t> out;
    for (const Cand& x : c) out.push_back(x.ip);
    return out;
}

std::string ipText(uint32_t ip) {
    char b[24];
    snprintf(b, sizeof b, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
    return b;
}

// --- HTTP (one request per connection) --------------------------------------------------------
void sendAll(Sock c, const char* d, size_t n) {
    while (n) {
        const int k = send(c, d, int(n), MSG_NOSIGNAL);
        if (k <= 0) return;
        d += k, n -= size_t(k);
    }
}

void reply(Sock c, int status, const char* type, const std::string& body) {
    const char* what = status == 200 ? "OK" : status == 404 ? "Not Found" : status == 405 ? "Method Not Allowed" : "Bad Request";
    char h[400];
    const int hl = snprintf(h, sizeof h,
                            "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                            "Referrer-Policy: no-referrer\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
                            status, what, type, body.size());
    sendAll(c, h, size_t(hl));
    sendAll(c, body.data(), body.size());
}

bool nameIs(const char* a, const char* b, size_t n) {  // (a header's name, any case)
    for (size_t i = 0; i < n; i++)
        if ((a[i] | 0x20) != (b[i] | 0x20)) return false;
    return true;
}

// One request, whole within 5 s and 8 KB: its method, path and body (in buf). False: none.
bool readRequest(Sock c, char* buf, size_t cap, char** method, char** path, char** body) {
    size_t n = 0, want = 0;
    char* hend = nullptr;
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (!hend || n < want) {
        if (n + 1 >= cap || Clock::now() >= until) return false;
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(c, &rs);
        timeval tv{0, 200000};
        const int sr = select(int(c) + 1, &rs, nullptr, nullptr, &tv);
        if (sr < 0) return false;
        if (sr == 0) continue;
        const int k = recv(c, buf + n, int(cap - 1 - n), 0);
        if (k <= 0) return false;
        n += size_t(k);
        buf[n] = 0;
        if (!hend && (hend = strstr(buf, "\r\n\r\n")) != nullptr) {
            unsigned long clen = 0;
            for (char* l = strstr(buf, "\r\n"); l && l < hend; l = strstr(l + 2, "\r\n"))
                if (nameIs(l + 2, "content-length:", 15)) clen = strtoul(l + 17, nullptr, 10);
            if (clen > cap / 2) return false;
            want = size_t(hend - buf) + 4 + clen;
        }
    }
    buf[want] = 0;
    *body = hend + 4;
    *hend = 0;
    char *sp1 = strchr(buf, ' '), *sp2 = sp1 ? strchr(sp1 + 1, ' ') : nullptr;
    if (!sp2) return false;
    *sp1 = *sp2 = 0;
    *method = buf, *path = sp1 + 1;
    return true;
}

// The page, in the menus' colors (hud_theme.h). The key is read from the address and
// taken out of it (and the browser's history) at once.
const char kPage[] =
    "<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><meta name=\"robots\" content=\"noindex\">\n"
    "<title>Other M Recompiled: log in to RetroAchievements</title>\n<style>\n"
    "body{margin:0;background:#060b16;color:#e6eef8;font:17px/1.45 system-ui,-apple-system,\"Segoe UI\",Roboto,sans-serif}\n"
    "main{max-width:30em;margin:0 auto;padding:22px 18px 40px}\n"
    ".k{color:#82afcd;font-size:13px;letter-spacing:.14em;text-transform:uppercase;margin:0}\n"
    "h1{color:#50dcff;font-size:23px;margin:4px 0 14px}\np{margin:0 0 14px}\n"
    "label{display:block;color:#82afcd;font-size:13px;letter-spacing:.1em;text-transform:uppercase;margin:16px 0 6px}\n"
    "input{box-sizing:border-box;width:100%;padding:12px;font-size:18px;color:#e6eef8;background:#0d1a2e;"
    "border:1.5px solid #3a78b0;border-radius:4px}\ninput:focus{outline:none;border-color:#82afcd}\n"
    "button{margin-top:22px;width:100%;padding:14px;font-size:18px;font-weight:600;letter-spacing:.1em;"
    "text-transform:uppercase;color:#50dcff;background:#13263f;border:1.5px solid #50dcff;border-radius:4px}\n"
    "button:disabled,input:disabled{opacity:.45}\n#s{margin-top:18px;min-height:1.5em;color:#50dcff;font-weight:600}\n"
    ".f{color:#8fb3d1;font-size:14px;margin-top:26px}\na{color:#82afcd}\n</style></head><body><main>\n"
    "<p class=\"k\">Other M Recompiled</p>\n<h1>Log in to RetroAchievements</h1>\n"
    "<p>Your name and password go to Other M Recompiled on your computer, which logs in to retroachievements.org once and keeps "
    "only a login token, never your password.</p>\n"
    "<form id=\"f\">\n<label for=\"u\">Username</label>\n"
    "<input id=\"u\" name=\"username\" autocomplete=\"username\" autocapitalize=\"off\" autocorrect=\"off\" "
    "spellcheck=\"false\" maxlength=\"63\" required>\n<label for=\"p\">Password</label>\n"
    "<input id=\"p\" name=\"password\" type=\"password\" autocomplete=\"current-password\" required>\n"
    "<button id=\"b\">Log in</button>\n</form>\n<p id=\"s\" role=\"status\"></p>\n"
    "<p class=\"f\">Your browser may call this page not secure: Other M Recompiled serves it on your own network, not the "
    "internet, and your password is scrambled before it's sent, with a key only the code on your screen holds.<br><br>"
    "Saved passwords: your browser offers the ones saved for this page's address, and RetroAchievements' is saved for "
    "retroachievements.org, so copy it from your password manager and paste it here. Once you're logged in, your "
    "browser may offer to save it for this page too, for next time.<br><br>"
    "No account yet? Make one at <a href=\"https://retroachievements.org\" rel=\"noreferrer\">retroachievements.org</a>, "
    "then come back here.</p>\n</main>\n<script>\n"
    "(function(){\n"
    "var f=document.getElementById('f'),u=document.getElementById('u'),p=document.getElementById('p'),"
    "b=document.getElementById('b'),s=document.getElementById('s'),key=null;\n"
    "try{var h=location.hash.slice(1).replace(/-/g,'+').replace(/_/g,'/');"
    "if(h){var t=atob(h+'==='.slice((h.length+3)%4));key=new Uint8Array(t.length);"
    "for(var i=0;i<t.length;i++)key[i]=t.charCodeAt(i);}}catch(e){key=null;}\n"
    "if(history.replaceState)history.replaceState(null,'',location.pathname);\n"
    "function say(t,end){s.textContent=t;if(end){u.disabled=p.disabled=b.disabled=true;}}\n"
    "function shut(){u.disabled=p.disabled=true;}\n"
    "if(!key||key.length!==64){say('Open this page from the code on your screen: scan it with your camera.',true);return;}\n"
    "f.addEventListener('submit',function(e){\n"
    "e.preventDefault();\n"
    "var pw=new TextEncoder().encode(p.value);\n"
    "if(pw.length>key.length){say('That password is too long for this page: log in with your browser on the computer instead.');return;}\n"
    "var x='';for(var i=0;i<key.length;i++){var v=(i<pw.length?pw[i]:0)^key[i];x+=(v<16?'0':'')+v.toString(16);}\n"
    "key=null;b.disabled=true;say('Logging in...');\n"
    "var r=new XMLHttpRequest();r.open('POST',location.pathname);\n"
    "r.setRequestHeader('Content-Type','application/x-www-form-urlencoded');r.timeout=120000;\n"
    "r.onload=function(){var j=null;try{j=JSON.parse(r.responseText);}catch(e){}\n"
    // (logged in: the form goes - browsers take a form gone after its request as a login that worked,
    // and offer to save it; turned down: the password field emptied, nothing to save)
    "if(j&&j.ok){f.style.display='none';s.textContent=j.msg;return;}\n"
    "p.value='';shut();say(j&&j.msg?j.msg:'Other M Recompiled sent back an answer this page can not read.');};\n"
    "r.onerror=r.ontimeout=function(){p.value='';shut();say('No answer from Other M Recompiled: is it still showing the code?');};\n"
    "r.send('u='+encodeURIComponent(u.value.trim())+'&p='+x);\n"
    "});\n})();\n</script></body></html>\n";

// --- the thread: while the code is shown -----------------------------------------------------
// A login the phone sent (body: u, the name; p, the password XORed with the key, 64 bytes as hex):
// handed to the game's thread, the outcome back to the phone. True: logged in.
bool phoneLogin(Sock c, const char* body, const uint8_t* pad, std::string& menuMsg) {
    std::string user, hex, pass, msg;
    bool got = formField(body, "u", user) && formField(body, "p", hex) && hex.size() == 2 * kPadLen && !user.empty() &&
               user.size() < 64;
    for (size_t i = 0; got && i < kPadLen; i++) {
        const int hi = hexv(hex[2 * i]), lo = hexv(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) got = false;
        else pass += char((hi << 4 | lo) ^ pad[i]);
    }
    if (const size_t z = pass.find('\0'); z != std::string::npos) pass.resize(z);  // (the padding)
    wipe(hex);
    bool ok = false;
    menuMsg.clear();
    static const bool testLog = EnvFlag("OTHERM_TEST_RA_PHONE");
    if (testLog) Log("phone login test: a password of %zu bytes", pass.size());  // (never in play)
    if (!got || pass.empty()) {
        Log("phone login: what the phone sent didn't read as a login");
        msg = "That didn't come through whole. Scan the new code on your screen.";
    } else {
        Log("phone login: the login came from the phone");
        setPhone(PhoneLogin::LoggingIn, nullptr);
        std::unique_lock lk(s_mu);
        s_user = user;
        s_pass = pass;
        s_pending = true, s_waiting = true, s_haveResult = false;
        const bool answered =
            s_cv.wait_for(lk, std::chrono::seconds(kLoginWaitSecs), [] { return s_haveResult || s_stopReq; }) && s_haveResult;
        s_waiting = false;
        if (s_pending) {  // (never picked up: the game's thread stopped)
            s_pending = false;
            wipe(s_user), wipe(s_pass);
        }
        ok = answered && s_resultOk;
        const std::string why = answered ? s_resultText : std::string("No answer from RetroAchievements.");
        lk.unlock();
        if (ok) {
            msg = "Logged in. The achievements you earn in Other M Recompiled go to your RetroAchievements account now. You can "
                  "close this page.";
        } else {
            menuMsg = why.empty() ? "No answer from RetroAchievements." : why;
            if (menuMsg.back() != '.' && menuMsg.back() != '!') menuMsg += '.';
            msg = menuMsg + " Scan the new code on your screen.";
        }
    }
    wipe(pass), wipe(user);
    reply(c, 200, "application/json; charset=utf-8",
          std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"msg\":\"" + jsonStr(msg) + "\"}");
    return ok;
}

void phoneThread() {
#ifdef _WIN32
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
#endif
    const bool local = EnvFlag("OTHERM_TEST_RA_LOCAL");  // (automated runs: this computer only)
    std::vector<uint32_t> ips = local ? std::vector<uint32_t>{0x7F000001u} : lanCandidates();
    const uint32_t route = routeIp();
    const char *fail = nullptr, *why = nullptr;
    Sock ls = kNoSock;
    int port = 0, pick = 0;
    if (ips.empty()) {
        fail = "This computer isn't on a network: connect it to your router or Wi-Fi, the same one as your phone.";
        why = "no network";
    } else {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(local ? INADDR_LOOPBACK : INADDR_ANY);
        a.sin_port = htons(kPagePort);
        socklen_t al = sizeof a;
        ls = socket(AF_INET, SOCK_STREAM, 0);
#ifndef _WIN32
        int one = 1;  // (the last code's connections still closing don't keep the port; Windows doesn't need it)
        if (ls != kNoSock) setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
#endif
        if (ls != kNoSock && bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {  // (taken: any port)
            Log("phone login: port %d is taken: another", kPagePort);
            a.sin_port = 0;
        }
        if (ls == kNoSock || (a.sin_port == 0 && bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) ||
            listen(ls, 4) != 0 || getsockname(ls, reinterpret_cast<sockaddr*>(&a), &al) != 0) {
            fail = "The login page couldn't be opened on this computer.";
            why = "couldn't listen";
        } else {
            port = ntohs(a.sin_port);
        }
    }
    static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
    uint8_t pad[kPadLen] = {}, secret[kSecretLen] = {};
    std::string path;
    bool fresh = true;  // a new code wanted
    int opened = 0, strays = 0;
    Clock::time_point deadline{};
    if (!fail)
        Log("phone login: the page is up on port %d (%s), for %d minutes at most; %zu address%s of this computer to "
                   "show, the first %s",
             port, local ? "this computer only: a test" : "the local network", kCodeSecs / 60, ips.size(),
             ips.size() == 1 ? "" : "es",
             local ? "127.0.0.1" : ips[0] == route ? "the one its route out uses" : "not the one its route out uses (a VPN's?)");
    while (!fail && !why) {
        if (fresh) {  // a new code: a new path, a new key
            fresh = false;
            if (!randomBytes(secret, sizeof secret) || !randomBytes(pad, sizeof pad)) {
                fail = "This computer gave no random numbers for the code.", why = "no random numbers";
                break;
            }
            const std::string sk = b64url(secret, sizeof secret);
            std::string pk = b64url(pad, sizeof pad);
            path = "/" + sk;
            std::string url = "http://" + ipText(ips[size_t(pick)]) + ":" + std::to_string(port) + "/" + sk + "#" + pk;
            const bool ok = qrcodegen_encodeText(url.c_str(), tmp, qr, qrcodegen_Ecc_LOW, qrcodegen_VERSION_MIN,
                                                 qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true);
            static const bool testLog = EnvFlag("OTHERM_TEST_RA_PHONE") && local;
            if (testLog && ok) {  // (a test: the address with its key, and the modules, row by row, to compare a screenshot with)
                Log("phone login test: %s", url.c_str());
                std::string rows;
                const int n = qrcodegen_getSize(qr);
                for (int y = 0; y < n; y++) {
                    for (int x = 0; x < n; x++) rows += qrcodegen_getModule(qr, x, y) ? '1' : '0';
                    rows += y + 1 < n ? "/" : "";
                }
                Log("phone login test: modules %d %s", n, rows.c_str());
            }
            wipe(url), wipe(pk);
            memset(tmp, 0, sizeof tmp);
            if (!ok) {
                fail = "The code couldn't be made.", why = "no code";
                break;
            }
            {
                std::lock_guard lk(s_mu);
                s_st.qr.assign(qr, qr + sizeof qr);
                s_st.size = qrcodegen_getSize(qr);
                s_st.where = ipText(ips[size_t(pick)]);
                s_st.whereN = pick + 1, s_st.whereCount = int(ips.size());
                s_st.state = PhoneLogin::Waiting;
            }
            memset(qr, 0, sizeof qr);
            deadline = Clock::now() + std::chrono::seconds(kCodeSecs);
        }
        const auto now = Clock::now();
        bool stop, next;
        Clock::time_point seen;
        {
            std::lock_guard lk(s_mu);
            stop = s_stopReq, next = s_next;
            s_next = false;
            seen = s_seen;
            s_st.secsLeft = now < deadline ? int(std::chrono::ceil<std::chrono::seconds>(deadline - now).count()) : 0;
        }
        if (stop) {
            why = "stopped";
            break;
        }
        if (now >= deadline) {
            why = "the code ran out";
            break;
        }
        if (now > seen + std::chrono::seconds(kUnseenSecs)) {
            why = "the menu page was closed";
            break;
        }
        if (next && ips.size() > 1) {  // (the row pressed again: the next address, a new code)
            pick = (pick + 1) % int(ips.size()), fresh = true;
            Log("phone login: address %d of %zu", pick + 1, ips.size());
            continue;
        }
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(ls, &rs);
        timeval tv{0, 250000};
        if (select(int(ls) + 1, &rs, nullptr, nullptr, &tv) <= 0) continue;
        const Sock c = accept(ls, nullptr, nullptr);
        if (c == kNoSock) continue;
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        static char buf[8192];
        char *method, *rpath, *body;
        if (readRequest(c, buf, sizeof buf, &method, &rpath, &body)) {
            if (path != rpath) {  // (another address: an old code's, a browser's favicon, anyone else on the network)
                if (!strays++) Log("phone login: a request for another address, not answered (more aren't logged)");
                reply(c, 404, "text/plain; charset=utf-8", "Not found\n");
            } else if (!strcmp(method, "GET")) {
                if (!opened++) Log("phone login: a phone opened the page");
                reply(c, 200, "text/html; charset=utf-8", kPage);
            } else if (!strcmp(method, "POST")) {
                std::string menuMsg;
                const bool in = phoneLogin(c, body, pad, menuMsg);
                memset(pad, 0, sizeof pad);
                fresh = true;  // (one try per code)
                if (in) {
                    std::lock_guard lk(s_mu);
                    s_st.done++;
                    why = "logged in";
                }
                setPhone(in ? PhoneLogin::Done : PhoneLogin::Waiting, &menuMsg);
            } else {
                reply(c, 405, "text/plain; charset=utf-8", "Not here\n");
            }
        }
        memset(buf, 0, sizeof buf);
        closeSock(c);
    }
    if (ls != kNoSock) closeSock(ls);
    memset(pad, 0, sizeof pad), memset(secret, 0, sizeof secret);
#ifdef _WIN32
    WSACleanup();
#endif
    Log("phone login: %s%s", fail ? "not started: " : "stopped: ", why ? why : "?");
    std::lock_guard lk(s_mu);
    if (fail) s_st.state = PhoneLogin::Failed, s_st.msg = fail;
    else if (!strcmp(why, "the code ran out")) s_st.state = PhoneLogin::Failed, s_st.msg = "The code ran out: press again for a new one.";
    else if (s_st.state != PhoneLogin::Done) s_st.state = PhoneLogin::Off, s_st.msg.clear();
    s_st.size = 0, s_st.secsLeft = 0;
    std::fill(s_st.qr.begin(), s_st.qr.end(), 0);
    s_running = false;
}

}  // namespace

// --- for the menu ----------------------------------------------------------------------------
void PhoneLoginStart() {
    std::lock_guard lk(s_mu);
    if (s_running) {  // (already up: the next address, if there is another)
        s_next = s_st.state == PhoneLogin::Waiting;
        return;
    }
    const unsigned done = s_st.done;
    s_st = PhoneLogin{};
    s_st.done = done;
    s_st.state = PhoneLogin::Waiting;
    s_running = true, s_stopReq = s_next = false;
    s_seen = Clock::now();
    try {
        std::thread(phoneThread).detach();
    } catch (...) {
        s_running = false;
        s_st.state = PhoneLogin::Failed;
        s_st.msg = "The login page couldn't be opened on this computer.";
    }
}

void PhoneLoginStop() {
    std::lock_guard lk(s_mu);
    s_stopReq = s_running;
    s_cv.notify_all();
}

PhoneLogin PhoneLoginStatus() {
    std::lock_guard lk(s_mu);
    s_seen = Clock::now();
    return s_st;
}

bool PhoneLoginDark(const PhoneLogin& p, int x, int y) {
    return p.size && !p.qr.empty() && qrcodegen_getModule(p.qr.data(), x, y);
}

// the game's thread (Frame / Idle): a login the phone sent goes to rcheevos like the menu's own
void PhoneLoginPoll() {
    // OTHERM_TEST_RA_PHONE=1 (tests): the code shows at start, the log has the page's address
    static const bool test = EnvFlag("OTHERM_TEST_RA_PHONE");
    static bool testChecked = false;
    if (!testChecked) {
        testChecked = true;
        if (test) PhoneLoginStart();
    }
    std::string user, pass;
    {
        std::lock_guard lk(s_mu);
        if (test && s_running) s_seen = Clock::now();  // (no menu in the test: kept up)
        if (!s_pending) return;
        s_pending = false;
        user.swap(s_user);
        pass.swap(s_pass);
    }
    if (!Enabled()) SetEnabled(true);  // logging in switches achievements on
    Log("phone login: logging in");
    Login(user, pass);
    wipe(pass);
    wipe(user);
}

// achievements.cpp onLogin: what the phone's page says next
void PhoneLoginResult(bool ok, const std::string& text) {
    std::lock_guard lk(s_mu);
    if (!s_waiting) return;
    s_haveResult = true;
    s_resultOk = ok;
    s_resultText = text;
    s_cv.notify_all();
}

}  // namespace Achievements
