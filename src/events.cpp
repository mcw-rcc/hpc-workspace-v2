/*
 *  hpc-workspace-v2
 *
 *  events.cpp
 *
 *  - event log: one JSON line per finished workspace action (MCW)
 *
 *  c++ version of workspace utility
 *  a workspace is a temporary directory created in behalf of a user with a limited lifetime.
 *
 *  (c) Holger Berger 2021,2023,2024,2025
 *
 *  hpc-workspace-v2 is based on workspace by Holger Berger, Thomas Beisel and Martin Hecht
 *
 *  hpc-workspace-v2 is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  hpc-workspace-v2 is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with workspace-ng  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "events.h"

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>

#include "caps.h"
#include "fmt/format.h"
#include "user.h"
#include "utils.h"

#ifdef WS_CAPA
    #include <sys/capability.h>
#endif

extern Cap caps;

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(fmt::format("{}: {}", what, std::strerror(errno)));
}

// file descriptor closed on every exit path
struct Fd {
    int fd;
    explicit Fd(int _fd) : fd(_fd) {}
    ~Fd() {
        if (fd != -1)
            close(fd);
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

// exact modes regardless of the caller's umask, and a caller's "ulimit -f" must not kill a
// command that already did its work (SIGXFSZ), the write just fails then
struct ProcessGuard {
    mode_t mask;
    void (*xfsz)(int);
    ProcessGuard() : mask(umask(0)), xfsz(signal(SIGXFSZ, SIG_IGN)) {}
    ~ProcessGuard() {
        signal(SIGXFSZ, xfsz);
        umask(mask);
    }
};

// Capability mode: make what we are permitted effective, restore the exact state afterwards.
// Not Cap::raise_cap()/lower_cap(): those exit on errors, and lower_cap() would take
// capabilities from ws_expirer, which runs as root and still needs them.
class CapGuard {
#ifdef WS_CAPA
    cap_t saved = nullptr;

  public:
    CapGuard() {
        if (!caps.hasCaps())
            return;
        saved = cap_get_proc();
        cap_t state = cap_get_proc();
        if (saved && state) {
            for (cap_value_t cap : {CAP_DAC_OVERRIDE, CAP_CHOWN, CAP_FOWNER}) {
                cap_flag_value_t permitted = CAP_CLEAR;
                if (cap_get_flag(state, cap, CAP_PERMITTED, &permitted) == 0 && permitted == CAP_SET)
                    cap_set_flag(state, CAP_EFFECTIVE, 1, &cap, CAP_SET);
            }
            cap_set_proc(state); // on failure the open below fails and is reported
        }
        if (state)
            cap_free(state);
    }
    ~CapGuard() {
        if (saved) {
            cap_set_proc(saved);
            cap_free(saved);
        }
    }
#else
  public:
    CapGuard() {}
    ~CapGuard() {}
#endif
    CapGuard(const CapGuard&) = delete;
    CapGuard& operator=(const CapGuard&) = delete;
};

std::string jsonString(const std::string& s) {
    std::string out = "\"";
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += ch;
        } else if (c < 0x20 || c >= 0x7f) {
            out += fmt::format("\\u{:04x}", static_cast<unsigned>(c));
        } else {
            out += ch;
        }
    }
    return out + "\"";
}

// local time with offset, 2027-01-12T09:14:03-0600
std::string timestamp(const std::time_t t) {
    struct tm tm {};
    char buf[64];
    localtime_r(&t, &tm);
    return std::string(buf, strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%z", &tm));
}

// short name of this host, safe as file name
std::string hostname() {
    char buf[HOST_NAME_MAX + 1] = {};
    if (gethostname(buf, sizeof(buf) - 1) != 0)
        return "unknown";
    std::string host;
    for (const char* p = buf; *p && *p != '.'; p++) {
        const bool ok =
            (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_';
        host += ok ? *p : '_';
    }
    return host.empty() ? "unknown" : host;
}

// environment values are set by the caller: take them only if they look right, and never rely on them
std::string envMatching(const char* name, const char* allowed, const size_t maxlen) {
    const char* value = std::getenv(name);
    if (!value)
        return "";
    const size_t len = strnlen(value, maxlen + 1);
    if (len == 0 || len > maxlen || std::strspn(value, allowed) != len)
        return "";
    return value;
}

void append(const Config& config, const std::string& line, const std::time_t now) {
    const std::string base = config.eventlogpath();
    const uid_t dbuid = config.dbuid();

    // the DB user owns the log. If we are root (ws_expirer) or have capabilities, what we create has to
    // be handed over, or the tools could not append to it later
    const bool handover = geteuid() != dbuid && (geteuid() == 0 || caps.hasCaps());

    // never follow symlinks below the configured directory, never reopen by path
    const Fd basefd(open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (basefd.fd == -1)
        fail(base);
    struct stat basestat {};
    if (fstat(basefd.fd, &basestat) != 0)
        fail(base);

    struct tm tm {};
    localtime_r(&now, &tm);
    char month[16];
    strftime(month, sizeof(month), "%Y-%m", &tm);

    // same mode as the base directory, group inherited from it if that is setgid
    if (mkdirat(basefd.fd, month, basestat.st_mode & 0777) == 0) {
        if (handover) {
            if (fchownat(basefd.fd, month, dbuid, static_cast<gid_t>(-1), AT_SYMLINK_NOFOLLOW) != 0) {
                const int err = errno;
                unlinkat(basefd.fd, month, AT_REMOVEDIR);
                errno = err;
                fail(fmt::format("chown {}/{}", base, month));
            }
        }
    } else if (errno != EEXIST) {
        fail(fmt::format("mkdir {}/{}", base, month));
    }
    const Fd monthfd(openat(basefd.fd, month, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (monthfd.fd == -1)
        fail(fmt::format("{}/{}", base, month));

    const std::string file = hostname() + ".jsonl";
    const int flags = O_WRONLY | O_APPEND | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
    bool created = false;
    int rawfd = openat(monthfd.fd, file.c_str(), flags);
    if (rawfd == -1 && errno == ENOENT) {
        rawfd = openat(monthfd.fd, file.c_str(), flags | O_CREAT | O_EXCL, 0640);
        created = rawfd != -1;
        if (!created && errno == EEXIST) // another process was faster
            rawfd = openat(monthfd.fd, file.c_str(), flags);
    }
    const Fd fd(rawfd);
    if (fd.fd == -1)
        fail(fmt::format("{}/{}/{}", base, month, file));
    struct stat filestat {};
    if (fstat(fd.fd, &filestat) != 0 || !S_ISREG(filestat.st_mode))
        throw std::runtime_error(fmt::format("{}/{}/{}: not a regular file", base, month, file));
    if (created && handover && fchown(fd.fd, dbuid, static_cast<gid_t>(-1)) != 0) {
        // capability mode without CAP_CHOWN: do not leave a log file that belongs to the calling user
        const int err = errno;
        unlinkat(monthfd.fd, file.c_str(), 0);
        errno = err;
        fail(fmt::format("chown {}/{}/{}", base, month, file));
    }

    // one write per line, so lines of processes on this host do not mix
    const std::string data = line + "\n";
    ssize_t written;
    do {
        written = write(fd.fd, data.data(), data.size());
    } while (written == -1 && errno == EINTR);
    if (written == -1)
        fail(fmt::format("write {}/{}/{}", base, month, file));
    if (static_cast<size_t>(written) != data.size())
        throw std::runtime_error(fmt::format("write {}/{}/{}: line cut short", base, month, file));
}

} // namespace

namespace events {

std::string format(const Event& event, const std::string& by, const std::string& host, const std::time_t now) {
    std::string line = fmt::format(R"({{"ts":"{}","action":{},"fs":{},"owner":{},"by":{},"ws":{})", timestamp(now),
                                   jsonString(event.action), jsonString(event.filesystem), jsonString(event.owner),
                                   jsonString(by), jsonString(event.workspace));
    if (!event.id.empty())
        line += fmt::format(R"(,"id":{})", jsonString(event.id));
    if (!event.target.empty())
        line += fmt::format(R"(,"into":{})", jsonString(event.target));
    if (event.expiration > 0)
        line += fmt::format(R"(,"expires":"{}")", timestamp(event.expiration));
    if (event.extensions >= 0)
        line += fmt::format(R"(,"ext_left":{})", event.extensions);
    line += fmt::format(R"(,"host":{})", jsonString(host));
    const std::string job = envMatching("SLURM_JOB_ID", "0123456789", 20);
    if (!job.empty())
        line += fmt::format(R"(,"job":"{}")", job);
    const std::string via = envMatching("WS_VIA", "abcdefghijklmnopqrstuvwxyz0123456789_-", 16);
    return line + fmt::format(R"(,"via":"{}"}})", via.empty() ? "cli" : via);
}

std::string nameFromId(const std::string& id, const std::string& owner, const bool deleted) {
    std::string name = id;
    if (!owner.empty() && name.rfind(owner + "-", 0) == 0)
        name.erase(0, owner.size() + 1);
    if (deleted) {
        const auto dash = name.rfind('-');
        if (dash != std::string::npos && dash > 0)
            name.erase(dash);
    }
    return name;
}

void log(const Config& config, const Event& event) noexcept {
    try {
        if (config.eventlogpath().empty())
            return;
        const ProcessGuard processguard;
        const CapGuard capguard;
        if (caps.isSetuid())
            caps.become_db(utils::SrcPos(__FILE__, __LINE__, __func__));
        const std::time_t now = std::time(nullptr);
        append(config, format(event, user::getUsername(), hostname(), now), now);
    } catch (const std::exception& e) {
        syslog(LOG_WARNING, "event log: %s of <%s> not recorded: %s", event.action.c_str(), event.workspace.c_str(),
               e.what());
    } catch (...) {
        syslog(LOG_WARNING, "event log: event not recorded");
    }
}

} // namespace events
