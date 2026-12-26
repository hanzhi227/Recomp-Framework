// Checks rt_game.auto_cloud_account_save (autocloud.c) with made-up saves in a scratch HOME: nothing is shared unless
// asked, two different saves are the player's choice, and no step that fails or is cut short loses a save.
// From the framework root:
//   clang -arch arm64 -I. -Iwin64/runtime -fsanitize=address,undefined
//     win64/tests/autocloud_test.c -o /tmp/autocloud_test
//   /tmp/autocloud_test [a folder on a small volume, which is filled up to check a full disk]
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// ---------------- a file operation that fails, or a process that ends there ----------------
enum { NO_FAULT, STOP_AT, FAIL_AT, FAIL_FROM };   // the process ends; one operation fails; it and all later ones do
static int fault;
static int fault_step;
static int step;

static int faulty(void) {
    step++;
    if (fault == STOP_AT && step == fault_step)
        _exit(42);
    if ((fault == FAIL_AT && step == fault_step) || (fault == FAIL_FROM && step >= fault_step)) {
        errno = ENOSPC;
        return 1;
    }
    return 0;
}
static ssize_t faulty_write(int file, const void *data, size_t size) {
    if (fault != NO_FAULT && step + 1 == fault_step)
        write(file, data, size / 2);   // cut short in the middle of the file
    return faulty() ? -1 : write(file, data, size);
}
static int faulty_mkdir(const char *path, mode_t mode) {
    return faulty() ? -1 : mkdir(path, mode);
}
static char *faulty_mkdtemp(char *path) {
    return faulty() ? NULL : mkdtemp(path);
}
static int faulty_symlink(const char *target, const char *path) {
    return faulty() ? -1 : symlink(target, path);
}
static int faulty_rename(const char *from, const char *to) {
    return faulty() ? -1 : rename(from, to);
}
static int faulty_renamex_np(const char *from, const char *to, unsigned int flags) {
    return faulty() ? -1 : renamex_np(from, to, flags);
}
static int faulty_full_sync(int file) {
    return faulty() ? -1 : fsync(file);   // F_FULLFSYNC waits for the drive: minutes over all these runs
}
#define fcntl(file, command) faulty_full_sync(file)
#define write faulty_write
#define mkdir faulty_mkdir
#define mkdtemp faulty_mkdtemp
#define symlink faulty_symlink
#define rename faulty_rename
#define renamex_np faulty_renamex_np
#include "../runtime/autocloud.c"
#undef fcntl
#undef write
#undef mkdir
#undef mkdtemp
#undef symlink
#undef rename
#undef renamex_np

// ---------------- what autocloud.c needs from the rest of the runtime ----------------
const RtGame rt_game = {
    .name = "Test Game",
    .data_name = "test-game",
    .env_prefix = "TESTGAME",
    .steam_app_id = 1,
    .auto_cloud_folder = "Test Game",
    .auto_cloud_account_save = "game.sav",
    .auto_cloud_unstarted_size = 0x200,
};

#define ACCOUNT 1234u
static uint32_t account = ACCOUNT;
static int answer;      // the button the player presses
static int questions;   // alerts with a choice
static int notices;     // alerts without one
static char asked[8192];   // the last question, its text and buttons

void rt_log(const char *format, ...) {
    if (!getenv("VERBOSE"))
        return;
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
}
const char *rt_game_env(const char *name) {
    char variable[64];
    snprintf(variable, sizeof variable, "TESTGAME_%s", name);
    return getenv(variable);
}
uint32_t rt_steam_account(void) {
    return account;
}
int host_alert(const HostAlert *alert) {
    rt_log("[alert] %s\n%s\n", alert->title, alert->text);
    if (!alert->button_count) {
        notices++;
        return 0;
    }
    questions++;
    snprintf(asked, sizeof asked, "%s", alert->text);
    for (int k = 0; k < alert->button_count; k++) {
        strlcat(asked, "|", sizeof asked);
        strlcat(asked, alert->buttons[k], sizeof asked);
    }
    return answer;
}

// ---------------- the scratch HOME ----------------
#define SAVE_SIZE 300000
static const char MAC = 'm';
static const char CLOUD = 'c';
static const char BLANK = 0;
static const char HEADER = 'H';         // capitals: a save without progress, zeros after its first bytes
static const char OTHER_HEADER = 'G';
#define HEADER_SIZE 0x107
static const char *parent = "/tmp";
static char home[PATH_MAX];
static char mac_folder[PATH_MAX];
static char steam_folder[PATH_MAX];
static char mac_file[PATH_MAX];
static char steam_file[PATH_MAX];

#define CHECK(condition) check((condition) != 0, #condition, __LINE__)
static void check(int passed, const char *condition, int line) {
    if (passed)
        return;
    fprintf(stderr, "FAILED at line %d (fault %d, step %d): %s\n", line, fault, fault_step, condition);
    exit(1);
}

static void fill(char *data, char content) {
    memset(data, 0, SAVE_SIZE);
    memset(data, content, content == HEADER || content == OTHER_HEADER ? HEADER_SIZE : SAVE_SIZE);
}

static void put_save(const char *path, char content) {
    char folder[PATH_MAX];
    snprintf(folder, sizeof folder, "%s", path);
    *strrchr(folder, '/') = 0;
    make_folders(folder);
    char *data = malloc(SAVE_SIZE);
    fill(data, content);
    FILE *file = fopen(path, "wb");
    CHECK(file && fwrite(data, 1, SAVE_SIZE, file) == SAVE_SIZE);
    CHECK(fclose(file) == 0);
    free(data);
}

// The content a whole save was made with; -1 when there is no file, -2 when it isn't a whole save.
static int content_of(const char *path) {
    static char data[SAVE_SIZE + 1];
    static char whole[SAVE_SIZE];
    FILE *file = fopen(path, "rb");
    if (!file)
        return -1;
    size_t size = fread(data, 1, sizeof data, file);
    fclose(file);
    fill(whole, data[0]);
    if (size != SAVE_SIZE || memcmp(data, whole, SAVE_SIZE))
        return -2;
    return data[0];
}

// Copies of a whole save anywhere below folder (links aren't followed).
static int copies_of(char content, const char *folder) {
    int copies = 0;
    DIR *directory = opendir(folder);
    if (!directory)
        return 0;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", folder, entry->d_name);
        if (entry->d_type == DT_DIR && strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
            copies += copies_of(content, path);
        else if (entry->d_type == DT_REG && content_of(path) == content)
            copies++;
    }
    closedir(directory);
    return copies;
}

static int files_named_sav(const char *folder) {
    int count = 0;
    DIR *directory = opendir(folder);
    if (!directory)
        return 0;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        const char *extension = strrchr(entry->d_name, '.');
        count += extension && !strcmp(extension, ".sav");
    }
    closedir(directory);
    return count;
}

static int shared(void) {
    return is_link(mac_folder) && points_to(mac_folder, steam_folder);
}

static void clean_up(void) {
    if (*home)
        removefile(home, NULL, REMOVEFILE_RECURSIVE);
    *home = 0;
}

// content < 0: no file
static void set_up(int mac, int cloud) {
    clean_up();
    fault = NO_FAULT;
    step = questions = notices = answer = linked = 0;
    account = ACCOUNT;
    snprintf(home, sizeof home, "%s/autocloud-XXXXXX", parent);
    CHECK(mkdtemp(home));
    char prefix[PATH_MAX];
    snprintf(prefix, sizeof prefix, "%s/library/steamapps/compatdata/1", home);
    make_folders(prefix);
    setenv("HOME", home, 1);
    setenv("STEAM_COMPAT_DATA_PATH", prefix, 1);
    setenv("TESTGAME_STEAM_SAVES", "1", 1);
    snprintf(mac_folder, sizeof mac_folder,
             "%s/Library/Application Support/test-game/c/users/Player/Saved Games/Test Game/%u", home, ACCOUNT);
    snprintf(steam_folder, sizeof steam_folder, "%s/pfx/drive_c/users/steamuser/Saved Games/Test Game/%u", prefix,
             ACCOUNT);
    snprintf(mac_file, sizeof mac_file, "%s/game.sav", mac_folder);
    snprintf(steam_file, sizeof steam_file, "%s/game.sav", steam_folder);
    if (mac >= 0)
        put_save(mac_file, (char)mac);
    if (cloud >= 0)
        put_save(steam_file, (char)cloud);
}

static void start(void) {
    linked = 0;
    rt_auto_cloud_start("");
}

static void check_untouched(int mac, int cloud) {
    CHECK(!is_link(mac_folder) && !rt_auto_cloud_linked());
    CHECK(content_of(mac_file) == mac && content_of(steam_file) == cloud);
}

// ---------------- the cases ----------------
static void test_off_by_default(void) {
    set_up(MAC, CLOUD);
    unsetenv("TESTGAME_STEAM_SAVES");
    start();
    check_untouched(MAC, CLOUD);
    CHECK(!questions && !notices && copies_of(MAC, home) == 1 && copies_of(CLOUD, home) == 1);
}

static void test_no_steam(void) {
    set_up(MAC, CLOUD);
    account = 0;
    start();
    check_untouched(MAC, CLOUD);
    set_up(MAC, CLOUD);
    unsetenv("STEAM_COMPAT_DATA_PATH");   // Steam runs, but didn't start the game
    start();
    check_untouched(MAC, CLOUD);
    CHECK(!questions && !notices);
}

static void test_only_mac(void) {
    set_up(MAC, -1);
    answer = 0;
    start();
    check_untouched(MAC, -1);
    CHECK(questions == 1);
    answer = 1;
    start();
    CHECK(shared() && rt_auto_cloud_linked() && content_of(steam_file) == MAC);
    CHECK(copies_of(MAC, home) == 3);   // Steam's, the backup and the folder as it was
    set_up(MAC, BLANK);
    answer = 1;
    start();
    CHECK(questions == 1 && shared() && content_of(mac_file) == MAC);
}

static void test_only_cloud(void) {
    set_up(-1, CLOUD);
    start();
    CHECK(!questions && shared() && content_of(mac_file) == CLOUD);
    set_up(BLANK, CLOUD);   // the game was started once here, without playing
    start();
    CHECK(!questions && shared() && content_of(mac_file) == CLOUD && copies_of(BLANK, home) == 1);
}

static void test_no_saves(void) {
    set_up(-1, -1);
    start();
    check_untouched(-1, -1);
    set_up(BLANK, BLANK);
    start();
    check_untouched(BLANK, BLANK);
    CHECK(!questions && !notices);
}

static void test_same(void) {
    set_up(MAC, MAC);
    start();
    CHECK(!questions && shared() && content_of(mac_file) == MAC);
}

static void test_different(void) {
    for (answer = 0; answer < 3; answer++) {
        int choice = answer;
        set_up(MAC, CLOUD);
        answer = choice;
        start();
        CHECK(questions == 1 && files_named_sav(steam_folder) == 1);
        CHECK(copies_of(MAC, home) && copies_of(CLOUD, home));
        if (choice == 0) {
            check_untouched(MAC, CLOUD);
            continue;
        }
        CHECK(shared() && content_of(mac_file) == (choice == 1 ? MAC : CLOUD));
        start();   // connected: nothing more to ask
        CHECK(questions == 1 && shared());
    }
}

#define MAC_LOOKS_UNSTARTED "This Mac's save looks like a game that hasn't been started"
#define CLOUD_LOOKS_UNSTARTED "Steam Cloud's save looks like a game that hasn't been started"

// One save has only a header: still the player's choice, with a warning about that one.
static void test_one_unstarted(void) {
    for (int choice = 0; choice < 3; choice++) {
        set_up(HEADER, CLOUD);
        answer = choice;
        start();
        CHECK(questions == 1 && strstr(asked, MAC_LOOKS_UNSTARTED) && !strstr(asked, CLOUD_LOOKS_UNSTARTED));
        CHECK(strstr(asked, "most likely in Steam Cloud's save"));
        CHECK(strstr(asked, "|Not Now|Use This Mac's Unstarted Save|Use Steam Cloud's Save"));
        CHECK(content_of(mac_file) == (choice == 2 ? CLOUD : HEADER));
        CHECK(copies_of(HEADER, home) && copies_of(CLOUD, home));

        set_up(MAC, HEADER);
        answer = choice;
        start();
        CHECK(questions == 1 && strstr(asked, CLOUD_LOOKS_UNSTARTED) && !strstr(asked, MAC_LOOKS_UNSTARTED));
        CHECK(strstr(asked, "most likely in this Mac's save"));
        CHECK(strstr(asked, "|Not Now|Use This Mac's Save|Use Steam Cloud's Unstarted Save"));
        CHECK(content_of(mac_file) == (choice == 2 ? HEADER : MAC));
        CHECK(copies_of(MAC, home) && copies_of(HEADER, home));
    }
    set_up(MAC, CLOUD);
    start();
    CHECK(questions == 1 && !strstr(asked, "nstarted") && !strstr(asked, "been started"));
}

// No side has more than a header: nothing to share, unless they are the same.
static void test_all_unstarted(void) {
    static const int cases[][2] = { { HEADER, OTHER_HEADER }, { HEADER, -1 }, { -1, HEADER }, { HEADER, BLANK } };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        set_up(cases[i][0], cases[i][1]);
        start();
        check_untouched(cases[i][0], cases[i][1]);
        CHECK(!questions && !notices);
    }
    set_up(HEADER, HEADER);
    start();
    CHECK(!questions && shared() && content_of(mac_file) == HEADER);
}

// One byte after the header is enough for a save not to look unstarted.
static void test_header_limit(void) {
    for (off_t offset = 0x1FF; offset <= 0x200; offset++) {
        set_up(HEADER, OTHER_HEADER);
        int file = open(mac_file, O_WRONLY);
        CHECK(pwrite(file, "x", 1, offset) == 1);
        close(file);
        start();
        CHECK(questions == (offset == 0x200));
    }
}

static void test_connected_later(void) {
    set_up(MAC, MAC);
    start();
    unsetenv("TESTGAME_STEAM_SAVES");   // started from Finder: still the shared save
    unsetenv("STEAM_COMPAT_DATA_PATH");
    start();
    CHECK(shared() && rt_auto_cloud_linked());

    setenv("TESTGAME_STEAM_SAVES", "0", 1);   // turned off: a copy of its own
    start();
    check_untouched(MAC, MAC);
    CHECK(!questions && !notices);

    set_up(MAC, MAC);
    start();
    CHECK(removefile(steam_folder, NULL, REMOVEFILE_RECURSIVE) == 0);   // the game was uninstalled in Steam
    unsetenv("STEAM_COMPAT_DATA_PATH");
    start();
    check_untouched(-1, -1);
    CHECK(notices == 1 && copies_of(MAC, home) == 3);   // the backups

    set_up(MAC, MAC);
    start();
    put_save(steam_file, CLOUD);
    char other[PATH_MAX];
    snprintf(other, sizeof other, "%s/other-library", home);   // the game moved to another Steam library
    setenv("STEAM_COMPAT_DATA_PATH", other, 1);
    answer = 0;
    start();
    CHECK(questions == 1 && shared() && content_of(mac_file) == CLOUD);
}

static void test_no_permission(void) {
    set_up(MAC, CLOUD);
    char data[PATH_MAX];
    snprintf(data, sizeof data, "%s/Library/Application Support/test-game", home);
    chmod(data, 0555);
    answer = 1;
    start();
    chmod(data, 0755);
    check_untouched(MAC, CLOUD);
    CHECK(notices == 1);

    set_up(MAC, CLOUD);
    chmod(steam_folder, 0555);
    answer = 1;
    start();
    chmod(steam_folder, 0755);
    check_untouched(MAC, CLOUD);
    CHECK(notices == 1);

    set_up(MAC, CLOUD);
    chmod(steam_file, 0);   // can't be read: not the same as no save
    start();
    chmod(steam_file, 0644);
    check_untouched(MAC, CLOUD);
    CHECK(notices == 1 && !questions);
}

// Every file operation in turn is where the process ends, fails, or finds the disk full from then on.
static void test_every_step(int kind, int cloud, int choice) {
    for (int at = 1;; at++) {
        set_up(MAC, cloud);
        answer = choice;
        pid_t child = fork();
        if (!child) {
            fault = kind;
            fault_step = at;
            start();
            _exit(step < at ? 0 : 1);   // 0: it was over before this step
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
        fault_step = at;   // for the message of a failed check
        int seen = content_of(mac_file);
        CHECK(seen == MAC || (shared() && seen == cloud && choice == 2));
        CHECK(copies_of(MAC, home) >= 1 && (cloud < 0 || copies_of((char)cloud, home) >= 1));
        CHECK(content_of(steam_file) == cloud || content_of(steam_file) == MAC);
        CHECK(files_named_sav(steam_folder) <= 1);
        if (kind == FAIL_AT && cloud >= 0 && !shared())
            CHECK(content_of(steam_file) == cloud);   // what was not shared must not reach the cloud
        start();   // the next run, with nothing in its way
        CHECK(shared() && content_of(mac_file) == (choice == 1 ? MAC : cloud));
        CHECK(copies_of(MAC, home) >= 1 && (cloud < 0 || copies_of((char)cloud, home) >= 1));
        if (WEXITSTATUS(status) == 0) {
            CHECK(at > 5);
            return;
        }
    }
}

// Turning it off, with each operation in turn as the last one.
static void test_every_step_of_turning_off(int kind) {
    for (int at = 1;; at++) {
        set_up(MAC, MAC);
        start();
        setenv("TESTGAME_STEAM_SAVES", "0", 1);
        pid_t child = fork();
        if (!child) {
            fault = kind;
            fault_step = at;
            start();
            _exit(step < at ? 0 : 1);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
        fault_step = at;
        CHECK(content_of(mac_file) == MAC && content_of(steam_file) == MAC);
        start();
        check_untouched(MAC, MAC);
        if (WEXITSTATUS(status) == 0)
            return;
    }
}

// A small volume with room for 0, 1, 2... more saves.
static void test_full_disk(const char *volume) {
    parent = volume;
    for (int room = 0; room < 5; room++) {
        set_up(MAC, CLOUD);
        char filler[PATH_MAX];
        snprintf(filler, sizeof filler, "%s/filler", home);
        int file = open(filler, O_WRONLY | O_CREAT, 0644);
        static const char block[4096] = { 1 };
        off_t size = 0;
        while (write(file, block, sizeof block) == sizeof block)
            size += sizeof block;
        CHECK(errno == ENOSPC && size > room * SAVE_SIZE);
        CHECK(ftruncate(file, size - room * SAVE_SIZE) == 0 && fsync(file) == 0);
        close(file);
        answer = 1;
        start();
        int connected = shared();
        CHECK(content_of(mac_file) == MAC && copies_of(CLOUD, home) >= 1);
        if (!connected)
            CHECK(notices == 1 && content_of(steam_file) == CLOUD);
        fprintf(stderr, "full disk, room for %d more: %s\n", room, connected ? "shared" : "refused, nothing changed");
        unlink(filler);
        start();
        CHECK(shared() && content_of(mac_file) == MAC && copies_of(CLOUD, home) >= 1);
    }
}

int main(int argc, char **argv) {
    test_off_by_default();
    test_no_steam();
    test_only_mac();
    test_only_cloud();
    test_no_saves();
    test_same();
    test_different();
    test_one_unstarted();
    test_all_unstarted();
    test_header_limit();
    test_connected_later();
    test_no_permission();
    for (int kind = STOP_AT; kind <= FAIL_FROM; kind++) {
        test_every_step(kind, CLOUD, 1);
        test_every_step(kind, CLOUD, 2);
        test_every_step(kind, -1, 1);
        test_every_step(kind, HEADER, 1);
        test_every_step_of_turning_off(kind);
    }
    if (argc > 1)
        test_full_disk(argv[1]);
    clean_up();
    fprintf(stderr, "autocloud_test: all passed\n");
    return 0;
}
