#pragma once
// RetroAchievements (achievements.cpp): rcheevos' rc_client (third_party/rcheevos, MIT) in softcore mode, with the player's
// own account and the set RetroAchievements has for the game (retroachievements.org/game/254). Everything here runs on
// the game's thread: the retrace drives rc_client and hands it the server's replies (HTTP on worker threads); Options
// and the start screen log in and list (settings_overlay.cpp).
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace Achievements {

void Frame();  // vi.cpp AdvanceRetrace: replies, then rc_client_do_frame
void Idle();   // Options (the game is paused) and the start screen (no game yet): replies, rc_client_idle

// Save states: the achievements' progress, kept in a small file beside the state (<state>.ra), so the state's own format
// and older states stay as they are.
void StateSaving(const std::filesystem::path& state);  // as the state is taken: the progress now
void StateSaved(const std::filesystem::path& state);   // the state is on disk (any thread): the progress goes beside it
void StateLoaded(const std::filesystem::path& state);  // the next Frame puts it back, or starts every achievement over

struct Status {
    bool enabled = false;
    bool busy = false;        // logging in or loading the game's achievements
    bool loggedIn = false;
    bool gameLoaded = false;  // the game is known and its set is loaded
    std::string user;         // display name
    uint32_t score = 0;       // softcore points
    std::string game;         // the set's title
    uint32_t unlocked = 0, total = 0, points = 0, pointsTotal = 0;
    std::string message;      // the last thing worth telling (login failed, a mod changes the game, ...)
};
Status Current();
bool Enabled();
void SetEnabled(bool on);
void Login(const std::string& user, const std::string& password);
void Logout();
bool DolphinLoginAvailable();
bool ImportDolphinLogin(std::string& message);  // Dolphin's RetroAchievements.ini (user + token)

// Login in the player's browser (ra_web_login.cpp): a page this program serves on 127.0.0.1 for 10 minutes; the name and
// password typed there go to Login() on the game's thread.
bool WebLoginStart(std::string& url, std::string& error);  // starts it (or keeps it): its address
void WebLoginStop();
bool WebLoginRunning();
void WebLoginPoll();                                    // Frame / Idle: a login the page sent
void WebLoginResult(bool ok, const std::string& text);  // what the page shows next

// Login from a phone (ra_phone.cpp): a QR code that opens a login page this computer serves on its local network while
// Options shows the code (5 minutes at most).
struct PhoneLogin {
    enum { Off, Waiting, LoggingIn, Done, Failed };
    int state = Off;             // Waiting with size 0: the code being made
    int size = 0;                // the code's modules a side (0: none)
    std::vector<uint8_t> qr;     // the code (PhoneLoginDark)
    std::string where;           // this computer's address on the network (shown in the menu, never logged)
    int whereN = 0, whereCount = 0;  // which of its addresses that is (asking again: the next)
    int secsLeft = 0;            // how long the code still works
    std::string msg;             // a login turned down, or why it stopped
    unsigned done = 0;           // logins that worked this way
};
void PhoneLoginStart();          // shows a code (and serves the page); while one is shown: the next address's
void PhoneLoginStop();
PhoneLogin PhoneLoginStatus();   // each frame Options shows it: also keeps it up
bool PhoneLoginDark(const PhoneLogin& p, int x, int y);
void PhoneLoginPoll();           // Frame / Idle: a login the phone sent
void PhoneLoginResult(bool ok, const std::string& text);

struct Achievement {
    uint32_t id = 0;
    std::string title, description, badgeUrl;
    uint32_t points = 0;
    bool unlocked = false;
    std::string progress;  // "3/10" for measured ones
};
std::vector<Achievement> List();  // the loaded set, locked first in the set's order

// Pop-ups for the overlay (unlocks, the game's start).
struct Popup {
    std::string title, text, badgeUrl;
    double shownAt = -1.0;  // the overlay's clock when it first drew it
};
std::vector<Popup>& Popups();  // the overlay draws and expires them

// A badge as an ImGui texture (ImTextureID), once downloaded; 0 until then.
uint64_t Image(const std::string& url);

}  // namespace Achievements
