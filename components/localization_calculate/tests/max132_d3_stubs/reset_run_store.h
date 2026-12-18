#pragma once

#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Fixed synthetic run IDs are immutable. Reset only run artifacts in the
 * dedicated host-test session before replaying the same fixture.
 * session_path is a borrowed, null-terminated directory path. */
static inline bool reset_fixture_runs(const char *session_path)
{
    DIR *directory = opendir(session_path);
    if (directory == NULL) {
        return false;
    }
    bool ok = true;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        const char *name = entry->d_name;
        if (strncmp(name, "localization_run_", 17U) != 0 &&
            strncmp(name, "localization_picks_", 19U) != 0 &&
            strncmp(name, "loc_pending_", 12U) != 0) {
            continue;
        }
        const char *suffix = strrchr(name, '.');
        if (suffix == NULL || strcmp(suffix, ".json") != 0) {
            continue;
        }
        char path[512];
        const int n = snprintf(path, sizeof(path), "%s/%s", session_path, name);
        if (n <= 0 || (size_t)n >= sizeof(path) || remove(path) != 0) {
            ok = false;
            break;
        }
    }
    return closedir(directory) == 0 && ok;
}
