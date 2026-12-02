// "Build on this PS5" in the Pit Stop placeholder: the player picks their Mario Kart World dump on the console's own
// storage, and the title builds the game itself (ps5build/install.c: lift, compile, link, shaders, install), with no PC.
//   picker   the storage roots that exist (/data, USB drives, extended storage), then folders; a folder holding the
//            game shows its version. A .nup dump is chosen with Cross: its version is read when it is picked.
//   confirm  version, dump, free space, a warning that a dump on a USB drive must stay connected (it is played in
//            place, never copied: a title's disk writes are slow; of a .nup only the ~70 MB ExeFS is copied)
//   build    ps5build_game on a thread: the step, its progress, the time so far and the last log lines; back asks
//            before stopping (the build ends at the next chunk or step)
//   result   done: leave and start the title again; failed: the reason, and back to the picker
// The engine is in the title only when ps5build/engine.c is linked in (the placeholder with the builder): it sets
// ps5_build_engine before main. Without it (the game's eboot, a placeholder without the builder) the pointer is NULL,
// ps5_build_init says so and the placeholder offers no button.
#include "ui/menu/ps5_build_ui.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

#include <algorithm>
#include <string>
#include <vector>

#include "imgui.h"

extern "C" {
#include "input/input_map.h"
#include "../../../ps5build/build.h"   // the engine's types only: the code comes through ps5_build_engine
}

extern "C" const Ps5BuildEngine *ps5_build_engine = nullptr;

namespace {

enum State { OFF, PICK, CONFIRM, RUN, ASK_CANCEL, DONE, FAILED };

struct Entry {
    std::string name;
    bool dir = false, nup = false;
    int version = 0;   // RtGame.version of the game inside (folders), 0 when none
};

// Where a dump can be: the console's storage roots, those that exist (the player sees the folders, not these paths)
const char *const ROOTS[] = {"/data", "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3", "/mnt/usb4", "/mnt/usb5",
                             "/mnt/usb6", "/mnt/usb7", "/mnt/ext0", "/mnt/ext1"};
const uint64_t SPACE_NEEDED = 800ull << 20;   // eboot.bin ~240 MB, spirv.nup ~370 MB, mkw.sym, a .nup's ExeFS ~70 MB

struct Ui {
    State state = OFF;
    char root[512] = "", kit[600] = "";
    int available = 0;
    int64_t free = -1;             // free_bytes(root) when the confirm screen opened
    std::string path;              // "" = the list of roots
    std::vector<Entry> entries;
    int sel = 0, moved = 0, hold = 0;
    int here = 0;                  // the version in the current folder
    std::string game_dir;          // where it is (the folder for the confirm screen)
    std::string target;            // what the build reads: the dump folder, or the .nup file
    // the build (shared with its thread)
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_t thread{};
    volatile int cancel = 0;
    int running = 0, rc = 0;
    char step[96] = "", err[2048] = "";
    long done = 0, total = 0;
    std::vector<std::string> log;
    double t0 = 0, t_end = 0;
    std::string dump;
    // for the estimate: the step being timed and when it began
    std::string eta_step;
    double eta_step_t0 = 0;
};

// The steps in order with their time on a base PS5 (the 1,026 s console build of 01/12/2026, 1.8.0, 4 / 12 / 8
// threads): what is left of the build is the rest of this step plus the typical time of each one after it.
struct StepTime {
    const char *step;
    double seconds;
};
const StepTime STEPS[] = {
    {"Checking the dump", 1},          {"Finding the game's functions", 55}, {"Compiling the game code", 625},
    {"Linking", 25},                   {"Reading the game's shaders", 7},    {"Translating the shaders", 290},
    {"Writing spirv.nup", 25},         {"Installing", 3},
};

// Seconds left: this step's from its own rate when it counts (and has counted enough), else its typical time less
// what it has run; then the typical time of every later step.
double eta_seconds(const std::string &step, long done, long total, double in_step) {
    int k = -1;
    for (int i = 0; i < (int)(sizeof STEPS / sizeof *STEPS); i++)
        if (step == STEPS[i].step) k = i;
    if (k < 0) return -1;
    double left;
    if (total > 0 && done >= 10 && in_step > 5) left = (double)(total - done) * in_step / (double)done;
    else left = STEPS[k].seconds - in_step > 10 ? STEPS[k].seconds - in_step : 10;
    for (int i = k + 1; i < (int)(sizeof STEPS / sizeof *STEPS); i++) left += STEPS[i].seconds;
    return left;
}

Ui g;

double now_s() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

bool is_dir(const char *p) {
    struct stat st;
    return !stat(p, &st) && S_ISDIR(st.st_mode);
}

std::string version_name(int v) {   // 180 -> "1.8.0"
    char b[32];
    snprintf(b, sizeof b, "%d.%d.%d", v / 100, v / 10 % 10, v % 10);
    return b;
}

int game_in(const std::string &dir, std::string *where) {
    if (!ps5_build_engine) return 0;
    char game[4200] = "";
    int v = ps5_build_engine->find_game(g.kit, dir.c_str(), game, sizeof game);
    if (v && where) *where = game;
    return v;
}

void list(const std::string &path) {
    g.path = path;
    g.entries.clear();
    g.sel = 0;
    if (path.empty()) {
        for (const char *r : ROOTS)
            if (is_dir(r)) {
                Entry e;
                e.name = r, e.dir = true;
                g.entries.push_back(e);
            }
        g.here = 0;
        return;
    }
    DIR *d = opendir(path.c_str());
    if (!d) fprintf(stderr, "ps5_build_ui: cannot open %s: %s\n", path.c_str(), strerror(errno));
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            std::string full = path + "/" + de->d_name;
            Entry e;
            e.name = de->d_name;
            e.dir = is_dir(full.c_str());
            size_t l = e.name.size();
            e.nup = !e.dir && l > 4 && !strcasecmp(e.name.c_str() + l - 4, ".nup");
            if (e.dir || e.nup) g.entries.push_back(e);
        }
        closedir(d);
    }
    std::sort(g.entries.begin(), g.entries.end(), [](const Entry &a, const Entry &b) {
        if (a.dir != b.dir) return a.dir;
        return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    // which folders hold the game: a few stat calls each, so only the first few hundred of a big folder
    for (size_t i = 0; i < g.entries.size() && i < 300; i++)
        if (g.entries[i].dir) g.entries[i].version = game_in(path + "/" + g.entries[i].name, nullptr);
    g.here = game_in(path, &g.game_dir);
}

std::string parent(const std::string &p) {
    for (const char *r : ROOTS)
        if (p == r) return "";
    size_t s = p.rfind('/');
    return s == std::string::npos || s == 0 ? "" : p.substr(0, s);
}

void on_log(void *, const char *line) {
    pthread_mutex_lock(&g.lock);
    g.log.push_back(line);
    if (g.log.size() > 9) g.log.erase(g.log.begin());
    pthread_mutex_unlock(&g.lock);
}

void on_progress(void *, const char *step, long done, long total) {
    pthread_mutex_lock(&g.lock);
    snprintf(g.step, sizeof g.step, "%s", step);
    g.done = done, g.total = total;
    pthread_mutex_unlock(&g.lock);
}

void *build_thread(void *) {
    char err[2048] = "";
    GameOptions o = {g.kit, g.dump.c_str(), g.root, 4, 12, 8, on_log, nullptr, on_progress, &g.cancel};
    int rc = ps5_build_engine->game(&o, err, sizeof err);
    pthread_mutex_lock(&g.lock);
    g.rc = rc;
    snprintf(g.err, sizeof g.err, "%s", err);
    g.running = 0;
    g.t_end = now_s();
    pthread_mutex_unlock(&g.lock);
    return nullptr;
}

void start() {
    g.dump = g.target;
    g.cancel = 0, g.rc = 0, g.err[0] = 0, g.step[0] = 0, g.done = g.total = 0;
    g.log.clear();
    g.running = 1;
    g.t0 = now_s();
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);   // rlift and clang recurse deeply on the main build thread
    if (pthread_create(&g.thread, &at, build_thread, nullptr)) {
        g.running = 0;
        snprintf(g.err, sizeof g.err, "could not start the build thread");
        g.state = FAILED;
    } else {
        pthread_detach(g.thread);
        g.state = RUN;
    }
    pthread_attr_destroy(&at);
}

#ifdef __PROSPERO__
// A title's statvfs is the platform layer's stand-in, which answers 16 GB free of 64 GB whatever the drive
// (PS5_PayloadSDK platform/src/libc.c fill_statvfs; the first try showed 16.0 GB on a console with 202 GB free).
// libkernel, which every title loads, exports _fstatfs. The fields read here open FreeBSD's struct statfs in every
// version of it (u32 version, u32 type, u64 flags, then u64 bsize, iosize, blocks, bfree, s64 bavail), so a large
// buffer is passed and only they are read.
extern "C" int _fstatfs(int fd, void *buf);
#endif

// Free bytes where dir's files land, or -1 when no reading works. One line per call to stderr (the kernel log): the
// first console try of the _fstatfs reading showed 0 MB free for the title's folder on a console with 165 GB free
// (01/12/2026), so each candidate's answer is logged.
int64_t free_bytes(const char *dir) {
#ifdef __PROSPERO__
    // dir itself as a directory (as opendir opens it), then a file in it (open(dir, O_RDONLY) alone gave EPERM for
    // /app0 on 01/12/2026), then the folder it is mounted from: a title's /app0 is its folder mounted into its
    // sandbox (PS5_PayloadSDK platform/src/probe_files.c), and that mount's own count need not be the drive's.
    // f_fstypename at 280 and f_mntfromname at 296 (MNAMELEN 88: the console's FreeBSD 11 struct statfs).
    std::string from, file = std::string(dir) + "/eboot.bin";
    int64_t best = -1;
    char line[900];
    int n = snprintf(line, sizeof line, "ps5_build_ui: free space of %s:", dir);
    for (int i = 0; i < 3; i++) {
        const char *path = i == 0 ? dir : i == 1 ? file.c_str() : from.c_str();
        if (i == 1 && best > 0) continue;
        if (i == 2 && (from.empty() || from[0] != '/' || from == dir)) break;
        int fd = open(path, i == 1 ? O_RDONLY : O_RDONLY | O_DIRECTORY);
        alignas(8) unsigned char st[4096] = {};
        int r = fd < 0 ? -1 : _fstatfs(fd, st);
        int e = errno;
        if (fd >= 0) close(fd);
        if (r) {
            n += snprintf(line + n, sizeof line - n, " %s failed (%s, errno %d);", path, fd < 0 ? "open" : "fstatfs", e);
            if (n >= (int)sizeof line) n = sizeof line - 1;
            continue;
        }
        uint64_t bsize, bavail;
        memcpy(&bsize, st + 16, 8);
        memcpy(&bavail, st + 48, 8);
        int64_t v = (int64_t)bavail < 0 ? 0 : (int64_t)(bavail * bsize);
        char type[17] = {}, mnt[89] = {};
        memcpy(type, st + 280, 16);
        memcpy(mnt, st + 296, 88);
        n += snprintf(line + n, sizeof line - n, " %s %.1f GB (%s from %s);", path, v / 1073741824.0, type, mnt);
        if (n >= (int)sizeof line) n = sizeof line - 1;
        if (from.empty()) from = mnt;
        best = std::max(best, v);
    }
    fprintf(stderr, "%s\n", line);
    // exactly 0 is what the sandbox mount said on the first try: taken as unknown, not as a full drive
    return best == 0 ? -1 : best;
#else
    struct statvfs v;
    return statvfs(dir, &v) ? -1 : (int64_t)((uint64_t)v.f_bavail * v.f_frsize);
#endif
}

void hint(const char *text) { ImGui::TextDisabled("%s", text); }

}  // namespace

extern "C" int ps5_build_init(const char *root_dir, char *why, size_t why_cap) {
    snprintf(g.root, sizeof g.root, "%s", root_dir);
    snprintf(g.kit, sizeof g.kit, "%s/builder/kit", root_dir);
    char p[700];
    snprintf(p, sizeof p, "%s/versions.txt", g.kit);
    struct stat st;
    g.available = ps5_build_engine && !stat(p, &st);
    if (!g.available && why && why_cap)
        snprintf(why, why_cap, ps5_build_engine ? "the builder's kit is missing (%s)" : "this title was made without the builder",
                 g.kit);
    return g.available;
}

extern "C" int ps5_build_active(void) { return g.state != OFF; }

extern "C" void ps5_build_open(void) {
    if (!g.available) return;
    list("");
    g.state = PICK;
}

extern "C" void ps5_build_draw(float scale) {
    const ImVec4 gold(0.95f, 0.72f, 0.18f, 1.0f), text(0.92f, 0.94f, 0.98f, 1.0f), soft(0.68f, 0.74f, 0.84f, 1.0f),
        good(0.32f, 0.88f, 0.48f, 1.0f), bad(0.95f, 0.35f, 0.35f, 1.0f);
    switch (g.state) {
    case OFF:
        break;
    case PICK: {
        ImGui::TextColored(text, "Build on this PS5: choose your Mario Kart World dump");
        ImGui::TextColored(soft, "%s", g.path.empty() ? "Storage" : g.path.c_str());
        ImGui::Spacing();
        const float list_h = ImGui::GetContentRegionAvail().y - 110.0f * scale;
        if (ImGui::BeginChild("##picker", ImVec2(-1.0f, list_h > 120.0f ? list_h : 120.0f), ImGuiChildFlags_Borders)) {
            if (g.entries.empty()) ImGui::TextDisabled(g.path.empty() ? "No storage found." : "Empty folder.");
            for (size_t i = 0; i < g.entries.size(); i++) {
                const Entry &e = g.entries[i];
                char label[600];
                if (e.dir && e.version) snprintf(label, sizeof label, "%s/   Mario Kart World %s", e.name.c_str(),
                                                 version_name(e.version).c_str());
                else snprintf(label, sizeof label, "%s%s", e.name.c_str(), e.dir ? "/" : "   (.nup dump)");
                ImGui::Selectable(label, (int)i == g.sel);
                if ((int)i == g.sel && g.moved) ImGui::SetScrollHereY(0.5f);
            }
        }
        ImGui::EndChild();
        g.moved = 0;
        if (g.here) {
            ImGui::TextColored(good, "Mario Kart World %s found here.", version_name(g.here).c_str());
            hint("Square: build from this folder    Cross: open    Circle: back");
        } else {
            ImGui::TextColored(soft, "Open the folder that holds exefs/ and romfs/ (or updates/), or pick a .nup dump.");
            hint("Cross: open    Circle: back    L / R: page");
        }
        break;
    }
    case CONFIRM: {
        const int64_t fb = g.free;
        ImGui::TextColored(text, "Build Mario Kart World %s on this PS5?", version_name(g.here).c_str());
        ImGui::Spacing();
        const bool nup = g.target.size() > 4 && !strcasecmp(g.target.c_str() + g.target.size() - 4, ".nup");
        ImGui::TextColored(soft, "Dump: %s", g.game_dir.c_str());
        ImGui::TextWrapped("%s %s",
                           nup ? "The game is played from this .nup file as it is: only its ExeFS (about 70 MB) is "
                                 "copied into the title."
                               : "The game is played from this folder as it is: nothing is copied.",
                           g.target.rfind("/mnt/usb", 0) == 0 ? "Keep this USB drive connected whenever you play."
                                                              : nup ? "Leave the file where it is."
                                                                    : "Leave the folder where it is.");
        ImGui::TextWrapped("The build takes about 20 minutes. Keep the console on and this screen open.");
        ImGui::Spacing();
        if (fb >= 0 && (uint64_t)fb < SPACE_NEEDED) {
            ImGui::TextColored(bad, "Not enough free space: %.0f MB free, about %.0f MB needed.", fb / 1048576.0,
                               SPACE_NEEDED / 1048576.0);
            hint("Circle: back");
        } else {
            if (fb < 0)   // not knowing is no reason to refuse: the build reports a full drive itself
                ImGui::TextColored(soft, "Free space could not be read: about %.0f MB is needed.", SPACE_NEEDED / 1048576.0);
            else
                ImGui::TextColored(soft, "Free space: %.1f GB", fb / 1073741824.0);
            ImGui::Spacing();
            hint("Cross: build    Circle: back");
        }
        break;
    }
    case RUN:
    case ASK_CANCEL: {
        pthread_mutex_lock(&g.lock);
        std::string step = g.step[0] ? g.step : "Starting";
        long done = g.done, total = g.total;
        std::vector<std::string> log = g.log;
        int running = g.running;
        pthread_mutex_unlock(&g.lock);
        double t = now_s() - g.t0;
        if (step != g.eta_step) g.eta_step = step, g.eta_step_t0 = now_s();
        double left = eta_seconds(step, done, total, now_s() - g.eta_step_t0);
        ImGui::TextColored(gold, "Building Mario Kart World %s", version_name(g.here).c_str());
        if (left < 0) ImGui::TextColored(soft, "%d:%02d elapsed", (int)t / 60, (int)t % 60);
        else if (left < 90) ImGui::TextColored(soft, "%d:%02d elapsed, about a minute left", (int)t / 60, (int)t % 60);
        else ImGui::TextColored(soft, "%d:%02d elapsed, about %d min left", (int)t / 60, (int)t % 60, (int)(left / 60 + 0.5));
        ImGui::Spacing();
        ImGui::TextColored(text, "%s", step.c_str());
        char overlay[64] = "";
        float frac = 0.0f;
        if (total > 0) frac = (float)done / (float)total, snprintf(overlay, sizeof overlay, "%ld / %ld", done, total);
        else if (total < 0) snprintf(overlay, sizeof overlay, "%ld so far", done);
        else frac = (float)(0.5 + 0.5 * sin(t * 2.0)) * 0.15f;   // a step without a count: a slow pulse
        ImGui::ProgressBar(frac > 1.0f ? 1.0f : frac, ImVec2(-1.0f, 28.0f * scale), overlay);
        ImGui::Spacing();
        for (const std::string &l : log) ImGui::TextDisabled("%s", l.c_str());
        ImGui::Spacing();
        if (g.state == ASK_CANCEL) ImGui::TextColored(bad, "Stop the build?  Cross: stop    Circle: keep building");
        else hint(g.cancel ? "Stopping..." : "Circle: stop");
        if (!running) g.state = g.rc ? FAILED : DONE;
        break;
    }
    case DONE: {
        double t = g.t_end - g.t0;
        ImGui::SetWindowFontScale(1.25f);
        ImGui::TextColored(good, "Build complete!");
        ImGui::SetWindowFontScale(1.0f);
        ImGui::Spacing();
        ImGui::TextWrapped("Mario Kart World %s was built on this PS5 in %d:%02d. Close and start Mario Kart World: Pit "
                           "Stop again from the PS5 home screen to play.",
                           version_name(g.here).c_str(), (int)t / 60, (int)t % 60);
        ImGui::Spacing();
        hint("Cross: exit now");
        break;
    }
    case FAILED:
        ImGui::SetWindowFontScale(1.2f);
        ImGui::TextColored(bad, strcmp(g.err, "cancelled") ? "The build failed" : "The build was stopped");
        ImGui::SetWindowFontScale(1.0f);
        ImGui::Spacing();
        ImGui::PushTextWrapPos(0);
        if (strcmp(g.err, "cancelled")) ImGui::TextUnformatted(g.err);
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        hint("Cross: choose a dump again    Circle: close");
        break;
    }
}

extern "C" int ps5_build_input(uint32_t pressed, uint32_t held, int32_t ly, int east_confirm) {
    // By the DualSense's labels, Cross confirms and Circle goes back, as the screens say: the runtime's layout follows
    // the Switch game's (A east on a Nintendo layout), which put "open" on Circle (01/12/2026, first try on the console)
    (void)east_confirm;
    const uint32_t ok = 1u << PAD_SOUTH, back = 1u << PAD_EAST;
    switch (g.state) {
    case OFF:
        return 0;
    case PICK: {
        // d-pad or stick, repeating while held: first after ~0.4 s, then every ~0.08 s (frames at 60 Hz)
        int dir = 0;
        uint32_t up = 1u << PAD_DPAD_UP, down = 1u << PAD_DPAD_DOWN;
        if ((held & up) || ly > 16000) dir = -1;
        else if ((held & down) || ly < -16000) dir = 1;
        int step = 0;
        if (dir) {
            if (g.hold == 0 || (g.hold > 24 && g.hold % 5 == 0)) step = dir;
            g.hold++;
        } else g.hold = 0;
        if (pressed & (1u << PAD_L)) step = -10;
        if (pressed & (1u << PAD_R)) step = 10;
        if (step && !g.entries.empty()) {
            g.sel = std::max(0, std::min((int)g.entries.size() - 1, g.sel + step));
            g.moved = 1;
        }
        if ((pressed & ok) && g.sel < (int)g.entries.size() && g.entries[g.sel].dir) {
            list(g.path.empty() ? g.entries[g.sel].name : g.path + "/" + g.entries[g.sel].name);
        } else if ((pressed & ok) && g.sel < (int)g.entries.size() && g.entries[g.sel].nup) {
            // a .nup dump: its version from its merged exefs/main (the package's table is read, ~24 MiB for the game)
            std::string file = g.path + "/" + g.entries[g.sel].name, where;
            int v = game_in(file, &where);
            if (v) {
                g.here = v, g.game_dir = where, g.target = file;
                g.free = free_bytes(g.root);
                g.state = CONFIRM;
            } else {
                g.entries[g.sel].name += "   (not a dump of a version this build knows)";
                g.entries[g.sel].nup = false;
            }
        } else if (pressed & back) {
            if (g.path.empty()) g.state = OFF;
            else {
                std::string from = g.path;
                list(parent(g.path));
                for (size_t i = 0; i < g.entries.size(); i++)   // back on the folder we came from
                    if (from == (g.path.empty() ? g.entries[i].name : g.path + "/" + g.entries[i].name))
                        g.sel = (int)i, g.moved = 1;
            }
        } else if ((pressed & (1u << PAD_WEST)) && g.here) {
            g.target = g.path;
            g.free = free_bytes(g.root);
            g.state = CONFIRM;
        }
        return 0;
    }
    case CONFIRM:
        if ((pressed & ok) && (g.free < 0 || (uint64_t)g.free >= SPACE_NEEDED)) start();
        else if (pressed & back) g.state = PICK;
        return 0;
    case RUN:
        if ((pressed & back) && !g.cancel) g.state = ASK_CANCEL;
        return 0;
    case ASK_CANCEL:
        if (pressed & ok) g.cancel = 1, g.state = RUN;
        else if (pressed & back) g.state = RUN;
        return 0;
    case DONE:
        return (pressed & ok) ? 1 : 0;
    case FAILED:
        if (pressed & ok) ps5_build_open();
        else if (pressed & back) g.state = OFF;
        return 0;
    }
    return 0;
}
