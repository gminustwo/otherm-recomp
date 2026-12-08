#pragma once
// Save sync with the player's own save server (the recomp-saves engine in src/save_sync/, copied unchanged): the
// game's save folder, NAND/title/00010000/<game>/data, goes up to the server after the game writes it and comes down
// before the game boots, so several devices continue from one save. On only when UserData/save_server.json exists
// (no file: nothing changes and the menus show nothing of it), and never in test runs.
#include "save_sync/recomp_saves_sync.h"

#include <filesystem>

namespace SaveSync {

// At startup, once the game's files are set up (the save folder is in the NAND, which needs them): reads
// save_server.json and asks the server in the background. Again after the start screen set the game up; once on, it
// stays on.
void Start();
// Right before the game boots (every way it starts): waits a few seconds at most for the server's answer.
void BeforeBoot();
// A clean quit (the window closed, Quit, an update, a restart): the last save goes up, a few seconds at most.
void Finish();

// The game's own save files (its NAND save folder, without the NAND layer's scratch copies), while sync is on.
bool IsSaveFile(const std::filesystem::path& hostPath);
// Marks a write to the save files (uploaded once they have been quiet for 3 s). Never blocks: NAND calls run on the
// game's fibers.
class WriteScope {
public:
    explicit WriteScope(bool saveFile);
    ~WriteScope();
    WriteScope(const WriteScope&) = delete;
    WriteScope& operator=(const WriteScope&) = delete;

private:
    bool m_on;
};

// For Options' "Save sync" rows.
recomp_saves::SyncStatus Status();
void KeepLocal();
void UseServer();
void Retry();

} // namespace SaveSync
