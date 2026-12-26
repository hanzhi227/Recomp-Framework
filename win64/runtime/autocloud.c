// Steam Auto-Cloud saves shared with the Windows version (opt-in: rt_game.auto_cloud_folder).
//
// Many games never call the Steam Cloud API: Steam Auto-Cloud syncs their saves, the Steam client itself running a
// rule such as "root WinSavedGames, MachineGames/<game>/base/savegame.user" on Windows' Saved Games folder. Steam for
// Mac resolves that Windows root for a game that runs through a compatibility tool, into the tool's Wine-style prefix
//   <library>/steamapps/compatdata/<app ID>/pfx/drive_c/users/steamuser/Saved Games
// and syncs it there before launch and after exit, in both directions, as the Windows client does. It only does so
// when the tool's internal name contains "proton"; NSR's tool ID, "nsr_proton", does (tools/nsr.py).
//
// So the guest's C:\users\Player\Saved Games\<auto_cloud_folder> becomes a link into that prefix: the game reads and
// writes the very files Steam syncs with Windows, with nothing to import. The framework's own Mac-only sync
// (rt_game.cloud_save_dir, steam.c) is then left off, since Steam already syncs these files.
//
// Nothing is deleted. Saves an earlier build made in the app's own folder are kept, the folder renamed to
// <auto_cloud_folder>.local-<date>; the game's auto_cloud_merge, if it has one, first brings what it wants of them
// into Steam's folder. <PREFIX>_LOCAL_SAVES=1 keeps saves in the app's folder (no link).
//
// A game that sets rt_game.auto_cloud_account_save works differently: nothing is shared until the player asks, and two
// different saves are the player's choice (share_account_save, below).
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "game.h"
#include "host/dialog.h"
#include "rt.h"

#define TOOL_GAMES_LIST "Library/Application Support/Steam/compatibilitytools.d/nsr_proton/games.conf"

static int linked;

int rt_auto_cloud_linked(void) {
    return linked;
}

static int is_folder(const char *path) {
    struct stat status;
    return stat(path, &status) == 0 && S_ISDIR(status.st_mode);
}

static int exists(const char *path) {
    struct stat status;
    return lstat(path, &status) == 0;
}

static void make_folders(const char *path) {
    char partial[PATH_MAX];
    snprintf(partial, sizeof partial, "%s", path);
    for (char *slash = partial + 1; *slash; slash++) {
        if (*slash == '/') {
            *slash = 0;
            mkdir(partial, 0755);
            *slash = '/';
        }
    }
    mkdir(partial, 0755);
}

static void copy_file(const char *from, const char *to) {
    FILE *input = fopen(from, "rb");
    if (!input)
        return;
    FILE *output = fopen(to, "wb");
    if (!output) {
        fclose(input);
        return;
    }
    char buffer[65536];
    size_t count;
    while ((count = fread(buffer, 1, sizeof buffer, input)) > 0)
        fwrite(buffer, 1, count, output);
    fclose(input);
    fclose(output);
}

// The files in rt_game.auto_cloud_carry (settings, which Steam doesn't sync) from an earlier folder into Steam's,
// where Steam's folder has none.
static void carry_settings(const char *earlier, const char *steam) {
    if (!rt_game.auto_cloud_carry)
        return;
    for (const char *const *name = rt_game.auto_cloud_carry; *name; name++) {
        char from[PATH_MAX];
        char to[PATH_MAX];
        snprintf(from, sizeof from, "%s/%s", earlier, *name);
        snprintf(to, sizeof to, "%s/%s", steam, *name);
        if (!exists(to))
            copy_file(from, to);
    }
}

// The game is registered with NSR (in the tool's games.conf), or this launch came through a compatibility tool.
static int launched_through_nsr(const char *home) {
    if (getenv("STEAM_COMPAT_DATA_PATH"))
        return 1;
    char path[PATH_MAX];
    char line[4096];
    char app_id[16];
    snprintf(path, sizeof path, "%s/" TOOL_GAMES_LIST, home);
    snprintf(app_id, sizeof app_id, "%u\t", rt_game.steam_app_id);
    FILE *list = fopen(path, "r");
    if (!list)
        return 0;
    int found = 0;
    while (!found && fgets(line, sizeof line, list))
        found = !strncmp(line, app_id, strlen(app_id));
    fclose(list);
    return found;
}

// The game's compatdata folder, in the Steam library that holds the game:
//   1. STEAM_COMPAT_DATA_PATH, which Steam sets for a compatibility tool (a launch from Steam);
//   2. next to the game folder (<library>/steamapps/common/<game>);
//   3. the default library.
static void compat_data_folder(const char *home, const char *game_dir, char *out, size_t size) {
    const char *from_steam = getenv("STEAM_COMPAT_DATA_PATH");
    if (from_steam && *from_steam) {
        snprintf(out, size, "%s", from_steam);
        return;
    }
    char library[PATH_MAX];
    snprintf(library, sizeof library, "%s", game_dir);
    char *common = strstr(library, "/steamapps/common/");
    if (common) {
        *common = 0;
        snprintf(out, size, "%s/steamapps/compatdata/%u", library, rt_game.steam_app_id);
        if (is_folder(out))
            return;
    }
    snprintf(out, size, "%s/Library/Application Support/Steam/steamapps/compatdata/%u", home, rt_game.steam_app_id);
}

// The game's data folder, worked out as files.c does (so that boot doesn't set up files.c's paths before the game's
// working folder is known).
static void data_folder(const char *home, char *out, size_t size) {
    const char *data = rt_game_env("DATA_DIR");
    if (data && *data)
        snprintf(out, size, "%s", data);
    else
        snprintf(out, size, "%s/Library/Application Support/%s", home, rt_game.data_name);
}

// The guest's C:\users\Player\Saved Games, as files.c maps drive C:
static void saved_games_folder(const char *home, char *out, size_t size) {
    char data[PATH_MAX];
    data_folder(home, data, sizeof data);
    snprintf(out, size, "%s/c/users/Player/Saved Games", data);
}

// The folders earlier runs kept next to the link, listed every time: the runtime re-executes itself once at startup,
// and the run that moved them may have been one whose log was replaced.
static void list_kept_folders(const char *saved_games) {
    char local[PATH_MAX];
    char steam[PATH_MAX];
    snprintf(local, sizeof local, "%s.local-", rt_game.auto_cloud_folder);
    snprintf(steam, sizeof steam, "%s.steam-", rt_game.auto_cloud_folder);
    DIR *folder = opendir(saved_games);
    if (!folder)
        return;
    struct dirent *entry;
    while ((entry = readdir(folder))) {
        if (!strncmp(entry->d_name, local, strlen(local)))
            rt_log("[cloud] earlier saves of this Mac kept in %s/%s\n", saved_games, entry->d_name);
        else if (!strncmp(entry->d_name, steam, strlen(steam)))
            rt_log("[cloud] Steam saves replaced by newer Mac ones kept in %s/%s\n", saved_games, entry->d_name);
    }
    closedir(folder);
}

// An earlier build's saves (a real folder where the link goes): the game merges what it wants into Steam's folder,
// the settings come along, and the folder is kept under another name. Returns 0 when it couldn't be moved aside.
static int keep_earlier_saves(const char *link, const char *steam, const char *saved_games, const char *stamp) {
    if (rt_game.auto_cloud_merge) {
        char backup[PATH_MAX];
        snprintf(backup, sizeof backup, "%s/%s.steam-%s", saved_games, rt_game.auto_cloud_folder, stamp);
        rt_game.auto_cloud_merge(link, steam, backup);
    }
    carry_settings(link, steam);
    char kept[PATH_MAX];
    snprintf(kept, sizeof kept, "%s.local-%s", link, stamp);
    if (rename(link, kept)) {
        rt_log("[cloud] could not move %s aside (%s): saves stay in the app's folder\n", link, strerror(errno));
        return 0;
    }
    return 1;
}

// ---------------- one save file per account, shared when the player asks ----------------
// rt_game.auto_cloud_account_save.
// For a rule such as "root WinSavedGames, <auto_cloud_folder>/{Steam3AccountID}, *.sav": only the account's own folder
// becomes the link. <PREFIX>_STEAM_SAVES=1 asks for it, =0 goes back to a folder of this Mac's own; without it nothing
// changes, so a game started outside Steam keeps the save it had.
//
// - The link is only made in a launch from Steam, which has just put the cloud's save in the prefix.
// - Two different saves, or one only this Mac has, are the player's choice. File dates don't settle it: Steam dates a
//   save when it downloads it.
// - Before anything is replaced, both saves are copied to <data>/save-backups/<date>, and the Mac's folder ends up
//   there whole. Files are written beside their final name and renamed, and the link takes the folder's place in one
//   step, so a run that stops anywhere leaves complete saves, and the next one starts over.
// - Nothing else is written in Steam's folder under a name the rule covers: the cloud may only have room for one file.

typedef struct {
    uint8_t *data;   // NULL: no save
    size_t size;
    size_t used;     // up to the last byte that isn't zero
    struct timespec date;
} Save;

typedef struct {
    char mac[PATH_MAX];       // the folder the game uses; once shared, a link to Steam's
    char steam[PATH_MAX];     // the account's folder in Steam's prefix
    char backups[PATH_MAX];
} SaveFolders;

enum { NOT_NOW, USE_MAC, USE_STEAM };

static void tell_player(const char *title, const char *text) {
    HostAlert alert = { .title = title, .text = text, .bring_to_front = 1 };
    rt_log("[cloud] %s: %s\n", title, text);
    host_alert(&alert);
}

static void save_path(char out[PATH_MAX], const char *folder) {
    snprintf(out, PATH_MAX, "%s/%s", folder, rt_game.auto_cloud_account_save);
}

// A game may make its save file at its full size before there is any progress in it (32 MB of zeros in one).
// That is no save; one with a little at the start (rt_game.auto_cloud_unstarted_size) is, but looks unstarted.
static size_t used_size(const Save *save) {
    size_t used = save->size;
    while (used && !save->data[used - 1])
        used--;
    return used;
}

static int looks_unstarted(const Save *save) {
    return save->data && save->used <= rt_game.auto_cloud_unstarted_size;
}

static int read_whole(int file, Save *save) {
    struct stat status;
    if (fstat(file, &status) || !S_ISREG(status.st_mode))
        return 0;
    save->size = (size_t)status.st_size;
    save->date = status.st_mtimespec;
    save->data = malloc(save->size + 1);
    if (!save->data)
        return 0;
    size_t done = 0;
    while (done < save->size) {
        ssize_t count = read(file, save->data + done, save->size - done);
        if (count <= 0)
            return 0;
        done += (size_t)count;
    }
    return 1;
}

static void free_save(Save *save) {
    free(save->data);
    save->data = NULL;
}

// Returns 0 when there is a file that can't be read: not the same as no save (data NULL).
static int read_save(const char *path, Save *save) {
    memset(save, 0, sizeof *save);
    int file = open(path, O_RDONLY);
    if (file < 0)
        return errno == ENOENT;
    int complete = read_whole(file, save);
    close(file);
    if (complete)
        save->used = used_size(save);
    if (!complete || !save->used)
        free_save(save);
    return complete;
}

static int same_save(const Save *a, const Save *b) {
    return a->size == b->size && !memcmp(a->data, b->data, a->size);
}

static int write_whole(int file, const Save *save) {
    size_t done = 0;
    while (done < save->size) {
        ssize_t count = write(file, save->data + done, save->size - done);
        if (count <= 0)
            return 0;
        done += (size_t)count;
    }
    return fcntl(file, F_FULLFSYNC) == 0 || fsync(file) == 0;   // not every volume has F_FULLFSYNC
}

// Puts a save at path in one step, once it has been read back. keep_date: with the save's own date, for a backup;
// else today's, for Steam to see a changed file.
static int write_save(const char *path, const Save *save, int keep_date) {
    char partial[PATH_MAX];
    snprintf(partial, sizeof partial, "%s.partial", path);
    int file = open(partial, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0)
        return 0;
    int written = write_whole(file, save);
    if (keep_date) {
        struct timespec dates[2] = { save->date, save->date };
        futimens(file, dates);
    }
    if (close(file))
        written = 0;
    Save check = { 0 };
    int good = written && read_save(partial, &check) && check.data && same_save(&check, save);
    if (written && !good)
        errno = EIO;
    free_save(&check);
    if (good && rename(partial, path) == 0)
        return 1;
    int error = errno;
    unlink(partial);
    errno = error;
    return 0;
}

// A new folder <data>/save-backups/<date>-<random>.
static int make_backup_folder(const SaveFolders *folders, char out[PATH_MAX]) {
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&now));
    make_folders(folders->backups);
    if (!is_folder(folders->backups) && mkdir(folders->backups, 0755))
        return 0;   // tried again for its errno, which the player is shown
    snprintf(out, PATH_MAX, "%s/%s-XXXXXX", folders->backups, stamp);
    return mkdtemp(out) != NULL;
}

static int back_up(const char *folder, const char *name, const Save *save) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s-%s", folder, name, rt_game.auto_cloud_account_save);
    return !save->data || write_save(path, save, 1);
}

// The link to Steam's folder takes the place of the Mac's folder, which goes to kept, in one step.
static int put_link(const SaveFolders *folders, const char *kept) {
    if (symlink(folders->steam, kept))
        return 0;
    int placed;
    if (exists(folders->mac))
        placed = renamex_np(kept, folders->mac, RENAME_SWAP) == 0;
    else
        placed = rename(kept, folders->mac) == 0;
    if (!placed) {
        int error = errno;
        unlink(kept);
        errno = error;
    }
    return placed;
}

// The other way: a folder of the Mac's own, with the save (if any) in it, takes the link's place.
static int remove_link(const SaveFolders *folders, const Save *save) {
    char backup[PATH_MAX];
    char folder[PATH_MAX];
    char path[PATH_MAX];
    if (!make_backup_folder(folders, backup))
        return 0;
    snprintf(folder, sizeof folder, "%s/folder", backup);
    save_path(path, folder);
    int done = mkdir(folder, 0755) == 0 && (!save->data || write_save(path, save, 1)) &&
               renamex_np(folder, folders->mac, RENAME_SWAP) == 0;
    if (done) {
        unlink(folder);   // the link, after the swap
        rmdir(backup);
    }
    return done;
}

static int ask_which_save(const SaveFolders *folders, const Save *mac, const Save *steam) {
    char date[64];
    char title[256];
    char warning[512] = "";
    char text[PATH_MAX + 2048];
    strftime(date, sizeof date, "%d %B %Y at %H:%M", localtime(&mac->date.tv_sec));
    if (!steam->data) {
        snprintf(title, sizeof title, "Share this Mac's %s save through Steam Cloud?", rt_game.name);
        snprintf(text, sizeof text,
                 "Steam has put no cloud save on this Mac. This Mac's save was last written on %s.\n\n"
                 "If you also play on Windows, or can't tell, choose \"Not Now\" and check in Steam that the game's "
                 "cloud status is up to date. If you share now and Steam finds another save later, it asks you to pick "
                 "one, and the other is lost.\n\n"
                 "\"Not Now\" changes nothing. A copy of the save is put here first:\n%s",
                 date, folders->backups);
        const char *buttons[] = { "Not Now", "Share This Mac's Save" };
        HostAlert alert = { .title = title, .text = text, .buttons = buttons, .button_count = 2, .bring_to_front = 1 };
        return host_alert(&alert) == 1 ? USE_MAC : NOT_NOW;
    }
    snprintf(title, sizeof title, "Which %s save do you want to continue with?", rt_game.name);
    int mac_unstarted = looks_unstarted(mac);
    int steam_unstarted = looks_unstarted(steam);   // never both: then there is nothing to ask
    if (mac_unstarted || steam_unstarted)
        snprintf(warning, sizeof warning,
                 "%s save looks like a game that hasn't been started: there is almost nothing in it. Your progress is "
                 "most likely in %s save. Don't choose the unstarted one unless you want to begin again.\n\n",
                 mac_unstarted ? "This Mac's" : "Steam Cloud's", mac_unstarted ? "Steam Cloud's" : "this Mac's");
    snprintf(text, sizeof text,
             "There are two different saves for your Steam account.\n\n%s"
             "This Mac's save is the one this app has been using. It was last written on %s.\n\n"
             "Steam Cloud's save is the one from the Windows version. Steam doesn't say when it was last played.\n\n"
             "The one you choose is used here and on Windows from now on. Both are copied here first, so you can go "
             "back:\n%s\n\n"
             "\"Not Now\" changes nothing: the game uses this Mac's save, and Steam Cloud keeps the other.",
             warning, date, folders->backups);
    const char *buttons[] = { "Not Now",
                              mac_unstarted ? "Use This Mac's Unstarted Save" : "Use This Mac's Save",
                              steam_unstarted ? "Use Steam Cloud's Unstarted Save" : "Use Steam Cloud's Save" };
    HostAlert alert = { .title = title, .text = text, .buttons = buttons, .button_count = 3, .bring_to_front = 1 };
    int button = host_alert(&alert);
    if (button == 1)
        return USE_MAC;
    return button == 2 ? USE_STEAM : NOT_NOW;
}

// Backs both saves up, puts the chosen one in Steam's folder and links to it. Returns 0 when a step failed, with the
// Mac's folder as it was.
static int connect_saves(const SaveFolders *folders, const Save *mac, const Save *steam, int choice) {
    char backup[PATH_MAX];
    char kept[PATH_MAX];
    char steam_path[PATH_MAX];
    if (!make_backup_folder(folders, backup))
        return 0;
    if (!back_up(backup, "this-mac", mac) || !back_up(backup, "steam-cloud", steam))
        return 0;
    make_folders(folders->steam);
    save_path(steam_path, folders->steam);
    if (choice == USE_MAC && !write_save(steam_path, mac, 0))
        return 0;
    snprintf(kept, sizeof kept, "%s/this-mac-folder", backup);
    if (put_link(folders, kept)) {
        rt_log("[cloud] the saves from before are kept in %s\n", backup);
        return 1;
    }
    int error = errno;
    if (choice == USE_MAC && steam->data && !write_save(steam_path, steam, 1))
        rt_log("[cloud] Steam's save could not be put back: it is in %s\n", backup);
    errno = error;
    return 0;
}

static int choose_and_connect(const SaveFolders *folders, const Save *mac, const Save *steam) {
    int same = mac->data && steam->data && same_save(mac, steam);
    int progress = (mac->data && !looks_unstarted(mac)) || (steam->data && !looks_unstarted(steam));
    if (!same && !progress) {
        // linking now would have the game make a blank save, or carry on an unstarted one, for Steam to upload
        rt_log("[cloud] no save with progress to share yet: the game uses this Mac's folder\n");
        return 0;
    }
    int choice = USE_STEAM;
    if (mac->data && !same)
        choice = ask_which_save(folders, mac, steam);
    if (choice == NOT_NOW) {
        rt_log("[cloud] not shared: the game uses this Mac's save\n");
        return 0;
    }
    if (connect_saves(folders, mac, steam, choice))
        return 1;
    char text[PATH_MAX + 512];
    snprintf(text, sizeof text,
             "%s. The game uses this Mac's save, as before. Any copies already made are in:\n%s", strerror(errno),
             folders->backups);
    tell_player("The saves could not be shared", text);
    return 0;
}

// The game's folder is a link to Steam's. Returns 0 when it had to be, or was asked to be, a folder again.
static int keep_link(const SaveFolders *folders, int turned_off) {
    char path[PATH_MAX];
    Save save;
    save_path(path, folders->mac);
    if (!read_save(path, &save)) {
        rt_log("[cloud] could not read %s\n", path);
        return 1;
    }
    int missing = !save.data;
    int unlinked = (turned_off || missing) && remove_link(folders, &save);
    int error = errno;
    free_save(&save);
    if (!turned_off && !missing)
        return 1;
    if (!unlinked)
        tell_player("The saves are still shared through Steam", strerror(error));
    else if (missing)
        // Steam removed its folder with the game, or its disk isn't there: a new game must not reach the cloud
        tell_player("The save shared through Steam is not on this Mac",
                    "Steam's folder has no save, so the game now starts with a separate one. To get yours back, quit "
                    "and start the game from Steam, which downloads it and asks which one to use.");
    else
        rt_log("[cloud] no longer shared: this Mac has its own copy of the save\n");
    return !unlinked;
}

static int points_to(const char *link, const char *target) {
    char current[PATH_MAX];
    ssize_t length = readlink(link, current, sizeof current - 1);
    if (length < 0)
        return 0;
    current[length] = 0;
    return !strcmp(current, target);
}

static int is_link(const char *path) {
    struct stat status;
    return lstat(path, &status) == 0 && S_ISLNK(status.st_mode);
}

static void connect_account(const SaveFolders *folders) {
    char path[PATH_MAX];
    Save mac;
    Save steam;
    save_path(path, folders->mac);
    int readable = read_save(path, &mac);
    save_path(path, folders->steam);
    readable &= read_save(path, &steam);
    if (readable)
        linked = choose_and_connect(folders, &mac, &steam);
    else
        tell_player("The saves were not shared", "One of the two saves could not be read. Nothing was changed.");
    free_save(&mac);
    free_save(&steam);
}

static void share_account_save(const char *home) {
    const char *setting = rt_game_env("STEAM_SAVES");
    const char *compat_data = getenv("STEAM_COMPAT_DATA_PATH");
    int turned_on = setting && !strcmp(setting, "1");
    int turned_off = setting && !strcmp(setting, "0");
    int from_steam = compat_data && *compat_data;
    uint32_t account = rt_steam_account();
    if (!account)
        return;   // offline the game uses another account's folder, which Steam doesn't sync

    SaveFolders folders;
    char saved_games[PATH_MAX];
    char data[PATH_MAX];
    saved_games_folder(home, saved_games, sizeof saved_games);
    data_folder(home, data, sizeof data);
    snprintf(folders.mac, sizeof folders.mac, "%s/%s/%u", saved_games, rt_game.auto_cloud_folder, account);
    snprintf(folders.backups, sizeof folders.backups, "%s/save-backups", data);
    snprintf(folders.steam, sizeof folders.steam, "%s/pfx/drive_c/users/steamuser/Saved Games/%s/%u",
             from_steam ? compat_data : "", rt_game.auto_cloud_folder, account);
    // room for the names added below: a cut-off path would be another file's
    if (strlen(folders.mac) + 128 > PATH_MAX || strlen(folders.steam) + 128 > PATH_MAX) {
        rt_log("[cloud] the save folder's path is too long to share\n");
        return;
    }

    if (is_link(folders.mac))
        linked = keep_link(&folders, turned_off);
    if (turned_on && !from_steam && !linked)
        rt_log("[cloud] start the game from Steam to share its save\n");
    if (turned_on && from_steam && !(linked && points_to(folders.mac, folders.steam))) {
        snprintf(data, sizeof data, "%s/%s", saved_games, rt_game.auto_cloud_folder);
        make_folders(data);
        connect_account(&folders);
    }
    if (linked)
        rt_log("[cloud] save: Steam Cloud, shared with Windows (%s)\n", folders.mac);
}

void rt_auto_cloud_start(const char *game_dir) {
    if (!rt_game.auto_cloud_folder || !rt_game.steam_app_id)
        return;
    const char *home = getenv("HOME");
    const char *local = rt_game_env("LOCAL_SAVES");
    if (!home)
        return;
    if (rt_game.auto_cloud_account_save) {
        share_account_save(home);
        return;
    }
    if (local && *local && strcmp(local, "0")) {
        rt_log("[cloud] %s_LOCAL_SAVES: saves stay in the app's folder\n", rt_game.env_prefix);
        return;
    }
    if (rt_game.auto_cloud_needs_nsr && !launched_through_nsr(home))
        return;   // as without this setting: rt_game.cloud_save_dir, if set, syncs the app's folder
    char steam_client[PATH_MAX];
    snprintf(steam_client, sizeof steam_client, "%s/Library/Application Support/Steam", home);
    if (!is_folder(steam_client)) {
        rt_log("[cloud] no Steam for Mac: saves stay in the app's folder\n");
        return;
    }

    char saved_games[PATH_MAX];
    char link[PATH_MAX];
    char compat_data[PATH_MAX];
    char steam[PATH_MAX];
    saved_games_folder(home, saved_games, sizeof saved_games);
    snprintf(link, sizeof link, "%s/%s", saved_games, rt_game.auto_cloud_folder);
    compat_data_folder(home, game_dir, compat_data, sizeof compat_data);
    snprintf(steam, sizeof steam, "%s/pfx/drive_c/users/steamuser/Saved Games/%s", compat_data,
             rt_game.auto_cloud_folder);
    if (rt_game.auto_cloud_create) {
        char inside[PATH_MAX];
        snprintf(inside, sizeof inside, "%s/%s", steam, rt_game.auto_cloud_create);
        make_folders(inside);
    } else {
        make_folders(steam);
    }
    make_folders(saved_games);
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&now));

    struct stat status;
    int already_linked = 0;
    if (lstat(link, &status) == 0) {
        if (S_ISLNK(status.st_mode)) {
            char current[PATH_MAX];
            ssize_t length = readlink(link, current, sizeof current - 1);
            if (length > 0) {
                current[length] = 0;
                already_linked = !strcmp(current, steam);
                if (!already_linked)   // another library, or an earlier build's prefix: its settings come along
                    carry_settings(current, steam);
            }
            if (!already_linked)
                unlink(link);
        } else if (!keep_earlier_saves(link, steam, saved_games, stamp)) {
            return;
        }
    }
    if (!already_linked && symlink(steam, link)) {
        rt_log("[cloud] could not link %s (%s): saves stay in the app's folder\n", link, strerror(errno));
        return;
    }
    linked = 1;
    rt_log("[cloud] saves: Steam Cloud, shared with Windows (%s)\n", steam);
    list_kept_folders(saved_games);
}
