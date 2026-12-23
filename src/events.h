#ifndef EVENTS_H
#define EVENTS_H

/*
 *  hpc-workspace-v2
 *
 *  events.h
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

#include <ctime>
#include <string>

#include "config.h"

// MCW: append-only log of finished workspace actions, for statistics and support.
//
// Layout: <eventlogpath>/<YYYY-MM>/<host>.jsonl. One file per host, because O_APPEND is only
// atomic between processes of one NFS client: two hosts appending to the same file could
// overwrite each other. One directory per month, so old history is removed by deleting files.
namespace events {

struct Event {
    std::string action;      // create, extend, release, restore, expire, delete
    std::string filesystem;  // name of the filesystem in the config
    std::string owner;       // owner of the workspace
    std::string workspace;   // name of the workspace, as the user knows it
    std::string id = {};     // name in the deleted area (release, expire, restore, delete), empty: left out
    std::string target = {}; // restore: workspace it was restored into, empty: left out
    long expiration = 0;     // create, extend: new expiration, 0: left out
    int extensions = -1;     // create, extend: extensions left, -1: left out
};

// the JSON line for an event, without newline (separate from log() for tests)
std::string format(const Event& event, const std::string& by, const std::string& host, std::time_t now);

// workspace name from a DB id: "owner-name", or "owner-name-timestamp" in the deleted area
std::string nameFromId(const std::string& id, const std::string& owner, bool deleted);

// Append the event if eventlogpath is configured. Never throws, never exits and never prints to
// the user: the action it reports is already done. Problems go to syslog. Call it with lowered
// privileges; in SUID mode it runs, and returns, as the DB user.
void log(const Config& config, const Event& event) noexcept;

} // namespace events

#endif
