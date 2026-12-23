// SPDX-License-Identifier: MIT

#include "store_update.h"

#include "logger.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <spawn.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace app {
namespace {

constexpr int64_t kDay = 24 * 60 * 60;
constexpr uint32_t kStartMs = 5000;
constexpr uint32_t kTickMs = 1000;
constexpr std::size_t kMaxAnswer = 2 * 1024 * 1024;
constexpr const char* kStoreFolder = "https://api.github.com/repos/CardputerZero/packages/contents/pool/main/";

// $1 = the address. With whatever this device has that can download.
constexpr const char* kFetch = R"FETCH(
if command -v curl >/dev/null 2>&1; then exec curl -fsSL --proto '=https' --tlsv1.2 --connect-timeout 15 --max-time 40 "$1"
elif command -v wget >/dev/null 2>&1; then exec wget -q --https-only -T 15 -t 1 -O - "$1"
elif command -v python3 >/dev/null 2>&1; then exec python3 -I -c 'import shutil, sys, urllib.request
shutil.copyfileobj(urllib.request.urlopen(sys.argv[1], timeout=15), sys.stdout.buffer)' "$1"
fi
exit 4
)FETCH";

int64_t now() { return static_cast<int64_t>(std::time(nullptr)); }

// The clock can also run backwards: it is wrong until the network has set it.
bool a_day_since(int64_t then) { return then > now() || now() - then >= kDay; }

bool is_version(const std::string& text) {
    return !text.empty() && text.size() <= 24 && text.find_first_not_of("0123456789.") == std::string::npos &&
           text.front() != '.' && text.back() != '.' && text.find("..") == std::string::npos;
}

bool fetch(const std::string& url, std::string& answer) {
    int out[2];
    if (pipe(out) != 0) return false;
    fcntl(out[0], F_SETFD, FD_CLOEXEC);
    fcntl(out[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&files, out[1], 1);
    posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
#ifdef __GLIBC__
    posix_spawn_file_actions_addclosefrom_np(&files, 3);  // it may outlive the app: keep nothing of ours open
#endif
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    sigset_t signals;
    sigemptyset(&signals);
    posix_spawnattr_setsigmask(&attributes, &signals);
    sigaddset(&signals, SIGPIPE);
    posix_spawnattr_setsigdefault(&attributes, &signals);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    const char* argv[] = {"sh", "-c", kFetch, "sh", url.c_str(), nullptr};
    pid_t pid = -1;
    const bool started = posix_spawnp(&pid, "sh", &files, &attributes, const_cast<char**>(argv), environ) == 0;
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&files);
    close(out[1]);
    bool whole = started;
    char buffer[4096];
    while (whole) {
        const ssize_t n = read(out[0], buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        answer.append(buffer, static_cast<std::size_t>(n));
        whole = answer.size() <= kMaxAnswer;
    }
    close(out[0]);
    if (!started) return false;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return whole && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

} // namespace

struct StoreUpdate::Look {
    std::atomic<bool> over{false};
    std::string newest;  // set before `over`; empty when the store could not be asked
};

StoreUpdate::StoreUpdate(Options options) : options_(std::move(options)) {}

StoreUpdate::~StoreUpdate() {
    if (timer_) lv_timer_delete(timer_);
}

void StoreUpdate::start() {
    if (!timer_) timer_ = lv_timer_create(tick_cb, kStartMs, this);
}

void StoreUpdate::tick_cb(lv_timer_t* timer) {
    auto* self = static_cast<StoreUpdate*>(lv_timer_get_user_data(timer));
    if (!self->begun_) {
        self->begun_ = true;
        lv_timer_set_period(timer, kTickMs);
        self->load();
        self->look();
    }
    if (self->tick()) return;
    self->timer_ = nullptr;
    lv_timer_delete(timer);
}

bool StoreUpdate::newer(const std::string& version, const std::string& than) {
    const char* a = version.c_str();
    const char* b = than.c_str();
    while (*a || *b) {
        char* end = nullptr;
        const unsigned long left = std::strtoul(a, &end, 10);
        a = *end == '.' ? end + 1 : end + std::char_traits<char>::length(end);
        const unsigned long right = std::strtoul(b, &end, 10);
        b = *end == '.' ? end + 1 : end + std::char_traits<char>::length(end);
        if (left != right) return left > right;
    }
    return false;
}

// The store keeps a file per version: "zerotube_0.1.8-m5stack1_arm64.deb.release.json". Of the
// strings in the answer only the file names begin with the package.
std::string StoreUpdate::newest(const std::string& answer, const std::string& package) {
    const std::string start = "\"" + package + "_";
    std::string best;
    for (auto at = answer.find(start); at != std::string::npos; at = answer.find(start, at)) {
        at += start.size();
        const auto version = answer.substr(at, std::min(answer.find_first_of("-_\"", at), answer.size()) - at);
        if (is_version(version) && (best.empty() || newer(version, best))) best = version;
    }
    return best;
}

void StoreUpdate::look() {
    if (look_ || !a_day_since(looked_at_)) return;
    auto look = std::make_shared<Look>();
    try {
        std::thread([look, package = options_.package] {
            std::string answer;
            if (fetch(kStoreFolder + package, answer)) look->newest = newest(answer, package);
            look->over = true;
        }).detach();
    } catch (const std::system_error&) {
        return;
    }
    look_ = std::move(look);
}

bool StoreUpdate::tick() {
    if (look_) {
        if (!look_->over) return true;
        const auto newest = look_->newest;
        look_.reset();
        if (newest.empty()) {
            LOG_INFO("could not ask the store for its version");  // the next start tries again
        } else {
            LOG_INFO("version in the store: {}, this one: {}", newest, options_.version);
            known_ = newer(newest, options_.version) ? newest : "";
            looked_at_ = now();
            save();
        }
    }
    if (known_.empty() || !a_day_since(told_at_)) return false;
    if (!options_.show(options_.name + " " + known_ + " is out. Open the Store to update it.")) return true;
    told_at_ = now();
    save();
    return false;
}

void StoreUpdate::load() {
    std::ifstream input(options_.state_path);
    std::string line;
    while (std::getline(input, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#') continue;
        const auto key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "looked") looked_at_ = std::strtoll(value.c_str(), nullptr, 10);
        else if (key == "told") told_at_ = std::strtoll(value.c_str(), nullptr, 10);
        else if (key == "version" && is_version(value) && newer(value, options_.version)) known_ = value;
    }
}

void StoreUpdate::save() const {
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(options_.state_path).parent_path(), error);
    const auto temporary = options_.state_path + ".tmp";
    {
        std::ofstream output(temporary, std::ios::trunc);
        output << "# The app wrote this: when it last asked the store for its version, when it last\n"
                  "# told you about a newer one, and which.\n"
               << "looked=" << looked_at_ << "\ntold=" << told_at_ << "\n";
        if (!known_.empty()) output << "version=" << known_ << "\n";
        output.close();
        if (output.fail()) {
            LOG_WARN("could not write {}", temporary);
            std::filesystem::remove(temporary, error);
            return;
        }
    }
    std::filesystem::rename(temporary, options_.state_path, error);
    if (error) LOG_WARN("could not write {}: {}", options_.state_path, error.message());
}

} // namespace app
