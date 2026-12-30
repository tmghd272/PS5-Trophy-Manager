// Trophy Manager web panel: the page and the few endpoints it needs.
// Game data goes through the same command handlers the desktop app uses
// (web_exec); only file and database work is done here.

#define TM_ROOT "/data/trophy_manager"
#define TM_DB   "trophy_ui/trophy_tracker.db"
#define TM_MAX  (48u << 20)

static void web_urldecode(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char h[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(h, NULL, 16); r += 3;
        } else { *w++ = *r; r++; }
    }
    *w = 0;
}

static size_t web_json_escape(uint8_t *out, size_t cap, const char *s) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && o + 8 < cap; p++) {
        if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = *p; }
        else if (*p < 0x20) o += snprintf((char *)out + o, cap - o, "\\u%04x", *p);
        else out[o++] = *p;
    }
    return o;
}

// The state files of one set, relative to /user/home/<uid>/.
static int tm_files(const char *npwr, int ps4, char out[4][128]) {
    static const char *const p5[] = { "np_uds/nobackup/stats/%s/stats.dat",
        "np_uds/nobackup/data/%s/events.dat", "np_uds/nobackup/events/%s/events.dat",
        "trophy2/nobackup/data/%s/TRPTITLE.DAT" };
    static const char *const p4[] = { "trophy/data/%s/trophy.img", "trophy/data/%s/sealedkey" };
    int n = ps4 ? 2 : 4;
    for (int i = 0; i < n; i++) snprintf(out[i], 128, ps4 ? p4[i] : p5[i], npwr);
    return n;
}

static void tm_flat(char *out, size_t sz, const char *rel) {
    snprintf(out, sz, "%s", rel);
    for (char *p = out; *p; p++) if (*p == '/') *p = '_';
}

// The account id named in any of the profile's PS5 trophy files, as hex.
static int tm_account(const char *uid, char out[17]) {
    char base[PATH_MAX], path[PATH_MAX]; uint8_t id[8]; int found = 0;
    snprintf(base, sizeof(base), "/user/home/%s/trophy2/nobackup/data", uid);
    DIR *d = opendir(base); if (!d) return 0;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s/TRPTITLE.DAT", base, e->d_name);
        FILE *in = fopen(path, "rb"); if (!in) continue;
        found = fseek(in, 0x200, SEEK_SET) == 0 && fread(id, 1, 8, in) == 8;
        fclose(in);
    }
    closedir(d);
    for (int i = 0; found && i < 8; i++) snprintf(out + i * 2, 3, "%02x", id[i]);
    return found;
}

// Creates the folders above a backup folder; only used when something is saved.
static void tm_mkparent(const char *dir) {
    char p[PATH_MAX];
    mkdir(TM_ROOT, 0755);
    mkdir(TM_ROOT "/backups", 0700);
    snprintf(p, sizeof(p), "%s", dir);
    char *s = strrchr(p, '/'); if (s) *s = 0;
    mkdir(p, 0700);
}

static void tm_rmparent(const char *dir) {   // only removes it when empty
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s", dir);
    char *s = strrchr(p, '/'); if (s) *s = 0;
    rmdir(p);
}

// backups/<game>_<account>_<profile>; folders made by older versions get the account added
static void tm_bakdir(char *out, size_t sz, const char *npwr, const char *uid, const char *name) {
    char acc[17] = "", old[PATH_MAX] = "";
    if (tm_account(uid, acc)) snprintf(out, sz, TM_ROOT "/backups/%s_%s_%s", npwr, acc, uid);
    else snprintf(out, sz, TM_ROOT "/backups/%s_%s", npwr, uid);
    struct stat st;
    DIR *d = stat(out, &st) != 0 ? opendir(TM_ROOT "/backups") : NULL;
    if (d) {
        struct dirent *e; size_t n = strlen(npwr), u = strlen(uid);
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l > n + u && !strncmp(e->d_name, npwr, n) && e->d_name[n] == '_' && !strcmp(e->d_name + l - u, uid)) {
                snprintf(old, sizeof(old), TM_ROOT "/backups/%s", e->d_name);
                break;
            }
        }
        closedir(d);
    }
    if (old[0] && (!acc[0] || rename(old, out) != 0)) snprintf(out, sz, "%s", old);
    if (name) { size_t l = strlen(out); snprintf(out + l, sz - l, "/%s", name); }
}

// Copy over dst, keeping dst's owner (or its folder's when dst is new).
static int tm_put(const char *src, const char *dst) {
    struct stat st; char dir[PATH_MAX];
    int had = stat(dst, &st) == 0;
    if (!had) {
        snprintf(dir, sizeof(dir), "%s", dst);
        char *s = strrchr(dir, '/'); if (s) *s = 0;
        if (stat(dir, &st) != 0) { mkdir(dir, 0700); if (stat(dir, &st) != 0) return -1; }
    }
    if (trophy_copy(src, dst) != 0) return -1;
    if (chown(dst, st.st_uid, st.st_gid) != 0) { /* best effort */ }
    chmod(dst, had ? (st.st_mode & 0777) : 0600);
    return 0;
}

static int tm_db_busy(const char *uid) {
    char j[PATH_MAX];
    snprintf(j, sizeof(j), "/user/home/%s/" TM_DB "-journal", uid);
    return file_exists(j);
}

// Copies the current state into a backup folder. Returns files copied, -1 on error.
static int tm_save(const char *npwr, const char *uid, int ps4, const char *name) {
    char dir[PATH_MAX], part[PATH_MAX], src[PATH_MAX], dst[PATH_MAX], flat[128], f[4][128];
    struct stat st;
    tm_bakdir(dir, sizeof(dir), npwr, uid, name);
    if (!strcmp(name, "original") && stat(dir, &st) == 0) return 1;   // never overwritten
    tm_bakdir(part, sizeof(part), npwr, uid, ".part");
    int n = tm_files(npwr, ps4, f), copied = 0;
    tm_mkparent(part);
    mkdir(part, 0700);
    for (int i = 0; i < n; i++) { tm_flat(flat, sizeof(flat), f[i]);
        snprintf(dst, sizeof(dst), "%s/%s", part, flat); unlink(dst); }
    snprintf(dst, sizeof(dst), "%s/tracker.db", part); unlink(dst);
    for (int i = 0; i < n; i++) {
        snprintf(src, sizeof(src), "/user/home/%s/%s", uid, f[i]);
        if (stat(src, &st) != 0) continue;
        tm_flat(flat, sizeof(flat), f[i]);
        snprintf(dst, sizeof(dst), "%s/%s", part, flat);
        if (trophy_copy(src, dst) != 0) return -1;
        copied++;
    }
    if (!copied) { rmdir(part); tm_rmparent(part); return 0; }
    snprintf(src, sizeof(src), "/user/home/%s/" TM_DB, uid);
    snprintf(dst, sizeof(dst), "%s/tracker.db", part);
    if (file_exists(src) && (tm_db_busy(uid) || trophy_copy(src, dst) != 0)) return -1;
    if (stat(dir, &st) == 0) {   // replace an earlier copy of the same name
        for (int i = 0; i < n; i++) { tm_flat(flat, sizeof(flat), f[i]);
            snprintf(dst, sizeof(dst), "%s/%s", dir, flat); unlink(dst); }
        snprintf(dst, sizeof(dst), "%s/tracker.db", dir); unlink(dst);
        rmdir(dir);
    }
    return rename(part, dir) == 0 ? copied : -1;
}

// The automatic backup, taken once. 1 = there is one, 0 = nothing to save, -1 = failed.
static int tm_save_auto(const char *npwr, const char *uid) {
    char dir[PATH_MAX]; struct stat st;
    tm_bakdir(dir, sizeof(dir), npwr, uid, "auto");
    if (stat(dir, &st) == 0) return 1;
    int r = tm_save(npwr, uid, 0, "auto");
    return r > 0 ? 1 : r;
}

// Changes the console's trophy database where it is, inside one SQLite
// transaction. The console keeps the file open, so it must never be swapped for
// another copy. A copy of the earlier state is kept first. 0 = ok.
static int tm_db_write(const char *uid, const char *bak, const char *sql, int need_change) {
    char db[PATH_MAX];
    snprintf(db, sizeof(db), "/user/home/%s/" TM_DB, uid);
    mkdir(TM_ROOT, 0755);
    if (!sql || trophy_copy(db, TM_ROOT "/tracker.bak") != 0) return -1;
    sqlite3 *h = NULL;
    int ok = sqlite3_open_v2(db, &h, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK;
    if (ok) sqlite3_busy_timeout(h, 3000);
    if (ok && bak) {
        char *a = sqlite3_mprintf("ATTACH %Q AS bak", bak);
        ok = a && sqlite3_exec(h, a, 0, 0, 0) == SQLITE_OK;
        sqlite3_free(a);
    }
    ok = ok && sqlite3_exec(h, "BEGIN IMMEDIATE", 0, 0, 0) == SQLITE_OK;
    ok = ok && sqlite3_exec(h, sql, 0, 0, 0) == SQLITE_OK && (!need_change || sqlite3_changes(h) > 0);
    ok = ok && sqlite3_exec(h, "COMMIT", 0, 0, 0) == SQLITE_OK;
    if (h) { if (!ok) sqlite3_exec(h, "ROLLBACK", 0, 0, 0); sqlite3_close(h); }
    return ok ? 0 : -1;
}

// Puts one game's rows back from a backup database. With bak == NULL the game is
// taken off the list until it is played again.
static int tm_row(const char *uid, const char *npwr, int ps4, const char *bak) {
    char db[PATH_MAX], key[48];
    snprintf(db, sizeof(db), "/user/home/%s/" TM_DB, uid);
    if (!file_exists(db)) return 0;
    if (tm_db_busy(uid)) return -1;
    snprintf(key, sizeof(key), "%s:%s", ps4 ? "10" : "20", npwr);
    // existing entries are edited, not replaced, the way a reset does it
    char *sql = bak
        ? sqlite3_mprintf("INSERT OR IGNORE INTO titles SELECT * FROM bak.titles WHERE titleid=%Q; "
                          "INSERT OR IGNORE INTO title_records SELECT * FROM bak.title_records WHERE titleid=%Q; "
                          "UPDATE title_records SET (unlocked_platinum_num, unlocked_gold_num, unlocked_silver_num, "
                          "unlocked_bronze_num, progress, time_last_update) = (SELECT unlocked_platinum_num, "
                          "unlocked_gold_num, unlocked_silver_num, unlocked_bronze_num, progress, time_last_update "
                          "FROM bak.title_records WHERE titleid=%Q) WHERE titleid=%Q AND EXISTS "
                          "(SELECT 1 FROM bak.title_records WHERE titleid=%Q); "
                          // the game's link to the set; an existing one is left as it is
                          "INSERT OR IGNORE INTO id_bindings SELECT * FROM bak.id_bindings WHERE titleid=%Q",
                          key, key, key, key, key, key)
        : sqlite3_mprintf("DELETE FROM trophy_trackings WHERE titleid=%Q; "
                          "DELETE FROM title_records WHERE titleid=%Q; "
                          "DELETE FROM titles WHERE titleid=%Q", key, key, key);
    int r = tm_db_write(uid, bak, sql, 0);
    sqlite3_free(sql);
    return r;
}

// Sets one game's earned counts and percentage (platinum is not part of the
// percentage). list = "platinum,gold,silver,bronze".
static const char *tm_count(const char *npwr, const char *uid, int ps4, const char *list) {
    int p, g, s, b; char db[PATH_MAX], key[48];
    if (sscanf(list, "%d,%d,%d,%d", &p, &g, &s, &b) != 4) return "bad counts";
    snprintf(db, sizeof(db), "/user/home/%s/" TM_DB, uid);
    if (!file_exists(db)) return "console trophy database not found";
    if (tm_db_busy(uid)) return "the console is writing its trophy database, try again";
    snprintf(key, sizeof(key), "%s:%s", ps4 ? "10" : "20", npwr);
    char *sql = sqlite3_mprintf("UPDATE title_records SET unlocked_platinum_num=%d, unlocked_gold_num=%d, "
        "unlocked_silver_num=%d, unlocked_bronze_num=%d, progress=IFNULL((SELECT (90*%d+30*%d+15*%d)*100/"
        "NULLIF(90*gold_num+30*silver_num+15*bronze_num,0) FROM titles WHERE titles.titleid=%Q),0) WHERE titleid=%Q",
        p, g, s, b, g, s, b, key, key);
    int r = tm_db_write(uid, NULL, sql, 1);
    sqlite3_free(sql);
    return r ? "the console count was not changed" : NULL;
}

// PS5 trophy files name their owner (account id, profile id) once and are
// protected by a SHA-256 after every 0x400 bytes, so another account's files
// can be re-signed for this one.
static int tm_ids(const char *dir, char f[4][128], int n, int flatten, uint8_t ids[12]) {
    for (int i = 0; i < n; i++) {
        const char *base = strrchr(f[i], '/'); base = base ? base + 1 : f[i];
        long off = !strcmp(base, "TRPTITLE.DAT") ? 0x200 : !strcmp(base, "stats.dat") ? 0x50 : -1;
        if (off < 0) continue;
        char path[PATH_MAX], flat[128];
        if (flatten) tm_flat(flat, sizeof(flat), f[i]);
        snprintf(path, sizeof(path), "%s/%s", dir, flatten ? flat : f[i]);
        FILE *in = fopen(path, "rb"); if (!in) continue;
        int ok = fseek(in, off, SEEK_SET) == 0 && fread(ids, 1, 12, in) == 12;
        fclose(in);
        if (ok) return 1;
    }
    return 0;
}

// Returns 0 when dst holds src with `from` replaced by `to`.
static int tm_resign(const char *src, const char *dst, const uint8_t from[12], const uint8_t to[12]) {
    FILE *in = fopen(src, "rb"); if (!in) return -1;
    uint8_t *d = malloc(4 * 1024 * 1024);
    size_t len = d ? fread(d, 1, 4 * 1024 * 1024, in) : 0;
    int whole = d && feof(in);
    fclose(in);
    if (!whole) { free(d); return -1; }
    for (size_t o = 0x40; o + 0x420 <= len; o += 0x420) {
        uint8_t hash[32]; int hit = 0;
        for (size_t i = o; i + 12 <= o + 0x400; i++) {
            if (memcmp(d + i, from, 12)) continue;
            if (!hit) { tm_sha256(d + o, 0x400, hash); if (memcmp(hash, d + o + 0x400, 32)) { free(d); return -1; } }
            memcpy(d + i, to, 12); hit = 1;
        }
        if (hit) tm_sha256(d + o, 0x400, d + o + 0x400);
    }
    FILE *out = fopen(dst, "wb");
    int ok = out && fwrite(d, 1, len, out) == len;
    if (out && fclose(out)) ok = 0;
    free(d);
    return ok ? 0 : -1;
}

// A PS4 image names its owner (account id, profile id) once in each of its two
// files. Another profile's trophies are copied into this profile's own image.
#define TM_XFER TM_ROOT "/xfer"
static long tm_owner_at(const uint8_t *d, long len, uint32_t user) {
    for (long o = 8; o + 8 <= len; o++)
        if (trp_u32be(d + o) == user && !trp_u32be(d + o + 4)) return o - 8;
    return -1;
}
static long tm_slurp(const char *path, uint8_t *d, long max) {
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    long n = (long)fread(d, 1, max, f);
    int whole = feof(f);
    fclose(f);
    return whole ? n : -1;
}
static int tm_open_copy(const char *img, const char *key) {   // mounts TM_XFER/trophy.img
    if (copy_file(img, TM_XFER "/trophy.img") || copy_file(key, TM_XFER "/trophy.img.bin")) return -1;
    return save_mount_internal(TM_XFER "/trophy.img") ? -1 : 0;
}

// Earned states and dates of a PS4 set, out of its TRPTITLE.DAT. The console's own
// read can stay old until the game runs; the file is current at once.
static int tm_rows_ps4(const uint8_t *d, long len, int8_t *state, uint64_t *when) {
    uint32_t count = len > 0x30 ? trp_u32be(d + 8) : 0;
    if (!count || count > 32 || 0x30 + (long)count * 0x20 > len) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = d + 0x30 + i * 0x20;
        uint32_t type = trp_u32be(e), size = trp_u32be(e + 4), num = trp_u32be(e + 12), off = trp_u32be(e + 20);
        if (type != 0x800) continue;
        if (size != 0x50 || trp_u32be(e + 16) || num > 4096 || (long)off + (long)num * 0x60 > len) return -1;
        for (uint32_t k = 0; k < num; k++) {
            const uint8_t *r = d + off + k * 0x60;
            uint32_t id = trp_u32be(r + 16);
            if (trp_u32be(r) != type || trp_u32be(r + 4) != size) return -1;
            if (id >= 128) continue;
            state[id] = trp_u32be(r + 20) & 1;
            when[id] = state[id] ? (uint64_t)trp_u32be(r + 32) << 32 | trp_u32be(r + 36) : 0;
        }
        return 0;
    }
    return -1;
}

static int tm_states4(uint32_t user, const char *npwr, int8_t *state, uint64_t *when) {
    static uint8_t d[1 << 17];
    char img[PATH_MAX], key[PATH_MAX], p[PATH_MAX];
    int r = -1;
    memset(state, -1, 128);
    snprintf(img, sizeof(img), "/user/home/%08x/trophy/data/%s/trophy.img", user, npwr);
    snprintf(key, sizeof(key), "/user/home/%08x/trophy/data/%s/sealedkey", user, npwr);
    if (!user || !file_exists(img) || !file_exists(key)) return -1;
    mkdir(TM_XFER, 0700);
    pthread_mutex_lock(&g_save_mtx);
    if (!tm_open_copy(img, key)) {
        snprintf(p, sizeof(p), "%s/TRPTITLE.DAT", SAVE_MNT);
        long len = tm_slurp(p, d, sizeof(d));
        if (len > 0) r = tm_rows_ps4(d, len, state, when);
        save_umount_internal(1);
    }
    if (!g_save_mounted) { unlink(TM_XFER "/trophy.img"); unlink(TM_XFER "/trophy.img.bin"); }
    pthread_mutex_unlock(&g_save_mtx);
    return r;
}

static const char *tm_xfer4(const char *npwr, const char *uid, const char *dir) {
    static const char *const names[2] = { "TRPTITLE.DAT", "TRPTRANS.DAT" };
    static uint8_t src[2][1 << 17], dst[2][1 << 17];
    long slen[2], dlen[2], at[2];
    char img[PATH_MAX], key[PATH_MAX], bimg[PATH_MAX], bkey[PATH_MAX], p[PATH_MAX], flat[128], rel[128];
    const char *err = NULL;
    snprintf(img, sizeof(img), "/user/home/%s/trophy/data/%s/trophy.img", uid, npwr);
    snprintf(key, sizeof(key), "/user/home/%s/trophy/data/%s/sealedkey", uid, npwr);
    snprintf(rel, sizeof(rel), "trophy/data/%s/trophy.img", npwr);
    tm_flat(flat, sizeof(flat), rel); snprintf(bimg, sizeof(bimg), "%s/%s", dir, flat);
    snprintf(rel, sizeof(rel), "trophy/data/%s/sealedkey", npwr);
    tm_flat(flat, sizeof(flat), rel); snprintf(bkey, sizeof(bkey), "%s/%s", dir, flat);
    if (!file_exists(img) || !file_exists(key)) return "open the game once on this profile, then import";
    mkdir(TM_XFER, 0700);
    pthread_mutex_lock(&g_save_mtx);

    // read the backup
    if (tm_open_copy(bimg, bkey)) err = "the backup's trophy image could not be opened";
    else {
        for (int i = 0; i < 2; i++) {
            snprintf(p, sizeof(p), "%s/%s", SAVE_MNT, names[i]);
            slen[i] = tm_slurp(p, src[i], sizeof(src[i]));
        }
        if (save_umount_internal(1)) err = "the image could not be closed, restart the console";
    }
    // edit a copy of this profile's image, keeping its own ids
    if (!err && tm_open_copy(img, key)) err = "this profile's trophy image could not be opened";
    else if (!err) {
        uint32_t user = (uint32_t)strtoul(uid, NULL, 16);
        for (int i = 0; i < 2 && !err; i++) {
            snprintf(p, sizeof(p), "%s/%s", SAVE_MNT, names[i]);
            dlen[i] = tm_slurp(p, dst[i], sizeof(dst[i]));
            at[i] = dlen[i] > 0 ? tm_owner_at(dst[i], dlen[i], user) : -1;
            if (at[i] < 0 || slen[i] != dlen[i] || trp_u32be(src[i] + at[i] + 12))
                err = "trophy files not as expected, nothing changed";
        }
        for (int i = 0; i < 2 && !err; i++) {
            memcpy(src[i] + at[i], dst[i] + at[i], 12);
            snprintf(p, sizeof(p), "%s/%s", SAVE_MNT, names[i]);
            FILE *f = fopen(p, "r+b");
            int ok = f && fwrite(src[i], 1, slen[i], f) == (size_t)slen[i];
            if (f && fclose(f)) ok = 0;
            if (!ok) err = "the image could not be edited, nothing changed";
        }
        if (save_umount_internal(err != NULL) && !err) err = "the image could not be re-sealed, nothing changed";
    }
    // reopen the result before it replaces the real one
    if (!err) {
        if (save_mount_internal(TM_XFER "/trophy.img")) err = "the new image did not reopen, nothing changed";
        else {
            for (int i = 0; i < 2; i++) {
                snprintf(p, sizeof(p), "%s/%s", SAVE_MNT, names[i]);
                if (tm_slurp(p, dst[i], sizeof(dst[i])) != slen[i] || memcmp(dst[i], src[i], slen[i]))
                    err = "the new image did not match, nothing changed";
            }
            if (save_umount_internal(1) && !err) err = "the image could not be closed, restart the console";
        }
    }
    if (!err && tm_put(TM_XFER "/trophy.img", img)) err = "a file could not be written";
    if (!g_save_mounted) { unlink(TM_XFER "/trophy.img"); unlink(TM_XFER "/trophy.img.bin"); }
    pthread_mutex_unlock(&g_save_mtx);
    return err;
}

// A set's definition folder. Reset removes it and keeps a copy here, which a
// restore puts back: without it the set is not listed (PS5) or not complete.
static void tm_confdir(char *out, size_t sz, const char *npwr, int ps4) {
    snprintf(out, sz, ps4 ? "/user/trophy/conf/%s" : "/user/trophy2/nobackup/conf/%s", npwr);
}

// Copies the files of one folder into another, leaving existing ones alone when
// keep is set. 0 = ok.
static int tm_copydir(const char *from, const char *to, int keep) {
    DIR *d = opendir(from); if (!d) return 0;
    struct dirent *e; char src[PATH_MAX], dst[PATH_MAX]; struct stat st; int bad = 0;
    while (!bad && (e = readdir(d))) {
        snprintf(src, sizeof(src), "%s/%s", from, e->d_name);
        if (stat(src, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(dst, sizeof(dst), "%s/%s", to, e->d_name);
        if (keep && file_exists(dst)) continue;
        bad = trophy_copy(src, dst) != 0;
    }
    closedir(d);
    return bad ? -1 : 0;
}

// back = 0 keeps a copy of the definitions, back = 1 restores what is missing.
static int tm_conf(const char *npwr, int ps4, int back) {
    char live[128], kept[128]; struct stat st;
    tm_confdir(live, sizeof(live), npwr, ps4);
    snprintf(kept, sizeof(kept), TM_ROOT "/conf/%s", npwr);
    if (stat(back ? kept : live, &st) != 0) return 0;
    if (back) { mkdir(live, 0770); chmod(live, 0770); return tm_copydir(kept, live, 1); }
    mkdir(TM_ROOT, 0755); mkdir(TM_ROOT "/conf", 0700); mkdir(kept, 0700);
    return tm_copydir(live, kept, 0);
}

static int tm_remove_conf(const char *npwr, int ps4) {
    char live[128], p[PATH_MAX];
    tm_confdir(live, sizeof(live), npwr, ps4);
    DIR *d = opendir(live); if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(p, sizeof(p), "%s/%s", live, e->d_name);
        unlink(p);
    }
    closedir(d);
    return rmdir(live);
}

// PS5 lists are built from the definitions, so they stay while another profile
// still has trophy files for the set.
static int tm_others_have(const char *npwr, const char *uid) {
    char f[4][128], p[PATH_MAX]; int n = tm_files(npwr, 0, f), found = 0;
    DIR *home = opendir("/user/home"); struct dirent *e;
    while (home && !found && (e = readdir(home))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, uid)) continue;
        for (int i = 0; i < n; i++) {
            snprintf(p, sizeof(p), "/user/home/%s/%s", e->d_name, f[i]);
            found |= file_exists(p);
        }
    }
    if (home) closedir(home);
    return found;
}

static const char *tm_restore(const char *npwr, const char *uid, int ps4, const char *name) {
    char dir[PATH_MAX], src[PATH_MAX], dst[PATH_MAX], flat[128], f[4][128];
    tm_bakdir(dir, sizeof(dir), npwr, uid, name);
    int n = tm_files(npwr, ps4, f), have = 0;
    for (int i = 0; i < n; i++) { tm_flat(flat, sizeof(flat), f[i]);
        snprintf(src, sizeof(src), "%s/%s", dir, flat); have += file_exists(src); }
    if (!have) return "that backup has no trophy files";   // would delete everything
    if (tm_save(npwr, uid, ps4, "original") < 0) return "could not keep the original state";
    // a backup from another profile or account is re-signed for this one
    uint8_t from[12], to[12]; int resign = 0;
    if (!ps4 && tm_ids(dir, f, n, 1, from)) {
        char home[PATH_MAX];
        snprintf(home, sizeof(home), "/user/home/%s", uid);
        if (tm_ids(home, f, n, 0, to)) resign = memcmp(from, to, 12) != 0;
        else if ((uint32_t)strtoul(uid, NULL, 16) != ((uint32_t)from[8] << 24 | from[9] << 16 | from[10] << 8 | from[11]))
            return "open the game once on this profile, then import";
    }
    // a PS4 import, or a backup made with another profile's key, is copied into this
    // profile's own image; the backup's image never replaces it
    if (ps4 && have != n) return "that backup is missing a PS4 trophy file";
    int cross = 0;
    if (ps4 && have == n) {
        tm_flat(flat, sizeof(flat), f[1]);
        snprintf(src, sizeof(src), "%s/%s", dir, flat);
        snprintf(dst, sizeof(dst), "/user/home/%s/%s", uid, f[1]);
        uint8_t a[256], b[256]; long la = tm_slurp(src, a, sizeof(a)), lb = tm_slurp(dst, b, sizeof(b));
        if (lb < 0 && !strcmp(name, "import")) return "open the game once on this profile, then import";
        cross = lb >= 0 && (!strcmp(name, "import") || la != lb || memcmp(a, b, la));
    }
    if (cross) { const char *e = tm_xfer4(npwr, uid, dir); if (e) return e; }
    for (int i = 0; !cross && i < n; i++) {
        tm_flat(flat, sizeof(flat), f[i]);
        snprintf(src, sizeof(src), "%s/%s", dir, flat);
        snprintf(dst, sizeof(dst), "/user/home/%s/%s", uid, f[i]);
        if (!file_exists(src)) { unlink(dst); continue; }
        if (resign) {
            char signed_[PATH_MAX];
            snprintf(signed_, sizeof(signed_), "%s/resigned", dir);
            if (tm_resign(src, signed_, from, to) != 0) return "a file could not be re-signed";
            int bad = tm_put(signed_, dst); unlink(signed_);
            if (bad) return "a file could not be written";
        } else if (tm_put(src, dst) != 0) return "a file could not be written";
    }
    if (tm_conf(npwr, ps4, 1)) return "files restored, trophy definitions not written";
    snprintf(src, sizeof(src), "%s/tracker.db", dir);
    if (file_exists(src) && tm_row(uid, npwr, ps4, src) != 0) return "files restored, console count not written";
    return NULL;
}

// Every saved backup on the console, one per line: game|profile|account|backup|ps4|name
static size_t tm_all_backups(char *out, size_t cap) {
    size_t o = 0; struct dirent *g, *b;
    DIR *d = opendir(TM_ROOT "/backups");
    while (d && (g = readdir(d))) {
        size_t l = strlen(g->d_name);
        if (l < 21 || strncmp(g->d_name, "NPWR", 4)) continue;
        char npwr[13], acc[17] = "", gdir[PATH_MAX], p[PATH_MAX];
        const char *uid = g->d_name + l - 8;
        snprintf(npwr, sizeof(npwr), "%.12s", g->d_name);
        if (l == 38) snprintf(acc, sizeof(acc), "%.16s", g->d_name + 13);
        snprintf(gdir, sizeof(gdir), TM_ROOT "/backups/%s", g->d_name);
        DIR *bd = opendir(gdir);
        while (bd && (b = readdir(bd)) && o + 600 < cap) {
            if (b->d_name[0] == '.' || !strcmp(b->d_name, "import") || !strcmp(b->d_name, "export")) continue;
            snprintf(p, sizeof(p), "%s/%s/trophy_data_%s_trophy.img", gdir, b->d_name, npwr);
            int ps4 = file_exists(p);
            char name[200] = "";
            snprintf(p, sizeof(p), "%s/%s/tracker.db", gdir, b->d_name);
            sqlite3 *h = NULL; sqlite3_stmt *st = NULL;
            if (file_exists(p) && sqlite3_open_v2(p, &h, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
                sqlite3_prepare_v2(h, "SELECT name FROM titles WHERE titleid=?", -1, &st, NULL) == SQLITE_OK) {
                char key[48]; snprintf(key, sizeof(key), "%s:%s", ps4 ? "10" : "20", npwr);
                sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
                if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
                    snprintf(name, sizeof(name), "%s", (const char *)sqlite3_column_text(st, 0));
            }
            sqlite3_finalize(st);
            if (h) sqlite3_close(h);
            for (char *c = name; *c; c++) if (*c == '|' || *c == '\n' || *c == '\r') *c = ' ';
            o += snprintf(out + o, cap - o, "%s|%s|%s|%s|%d|%s\n", npwr, uid, acc, b->d_name, ps4, name);
        }
        if (bd) closedir(bd);
    }
    if (d) closedir(d);
    return o;
}

// PS4 reset: clears what unlocks wrote into TRPTITLE/TRPTRANS. Returns 0, or -1
// when the file is not laid out as expected (nothing is changed then).
static int tm_clear_ps4(uint8_t *d, long len, int trans) {
    uint32_t count = len > 0x30 ? trp_u32be(d + 8) : 0, found = 0;
    if (!count || count > 32 || 0x30 + (long)count * 0x20 > len) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = d + 0x30 + i * 0x20;
        uint32_t type = trp_u32be(e), size = trp_u32be(e + 4), num = trp_u32be(e + 12), off = trp_u32be(e + 20);
        uint32_t want = trans ? (type == 0x100 ? 0x160 : type == 0x200 ? 0xA0 : 0)
                              : (type == 0x600 ? 0xA0 : type == 0x700 ? 0x60 : type == 0x800 ? 0x50 : 0);
        if (!want) continue;
        if (size != want || trp_u32be(e + 16) || num > 4096 || (long)off + (long)num * (size + 16) > len) return -1;
        for (uint32_t k = 0; k < num; k++) {
            uint8_t *r = d + off + k * (size + 16);
            if (trp_u32be(r) != type || trp_u32be(r + 4) != size) return -1;
            size_t from = 0;
            if (type == 0x800) from = 0x14;                      // a trophy: state and dates
            else if (type == 0x700) from = 0x20;                 // a group: date and earned mask
            else if (type == 0x600) from = 0x40;                 // the title: dates and earned mask
            else if (type == 0x200 && k) from = 0x14;            // history after the first entry
            else if (type == 0x100) { memset(r + 0x44, 0, 4); r[0x47] = 1; }   // history length
            if (from) memset(r + from, 0, size + 16 - from);
        }
        found++;
    }
    return found == (trans ? 2u : 3u) ? 0 : -1;
}

#define TM_DAMAGED "could not keep these trophy files: "
// Clears a profile's PS4 trophies inside its own image. The files stay, so the game
// starts normally and other profiles keep their trophy list.
static const char *tm_reset4(const char *npwr, const char *uid) {
    static const char *const names[2] = { "TRPTITLE.DAT", "TRPTRANS.DAT" };
    static uint8_t want[2][1 << 17], got[1 << 17];
    long len[2];
    char img[PATH_MAX], key[PATH_MAX], p[PATH_MAX];
    const char *err = NULL;
    snprintf(img, sizeof(img), "/user/home/%s/trophy/data/%s/trophy.img", uid, npwr);
    snprintf(key, sizeof(key), "/user/home/%s/trophy/data/%s/sealedkey", uid, npwr);
    if (!file_exists(img) || !file_exists(key)) return TM_DAMAGED "they are missing";
    if (tm_db_busy(uid)) return "the console database is busy, nothing changed";
    mkdir(TM_XFER, 0700);
    pthread_mutex_lock(&g_save_mtx);
    if (tm_open_copy(img, key)) err = TM_DAMAGED "the image could not be opened";
    else {
        for (int i = 0; i < 2 && !err; i++) {
            snprintf(p, sizeof(p), "%s/%s", SAVE_MNT, names[i]);
            len[i] = tm_slurp(p, want[i], sizeof(want[i]));
            if (len[i] <= 0 || tm_clear_ps4(want[i], len[i], i)) err = TM_DAMAGED "they are not as expected";
        }
        for (int i = 0; i < 2 && !err; i++) {
            snprintf(p, sizeof(p), "%s/%s", SAVE_MNT, names[i]);
            FILE *f = fopen(p, "r+b");
            int ok = f && fwrite(want[i], 1, len[i], f) == (size_t)len[i];
            if (f && fclose(f)) ok = 0;
            if (!ok) err = "the image could not be edited, nothing changed";
        }
        if (save_umount_internal(err != NULL) && !err) err = "the image could not be re-sealed, nothing changed";
    }
    // reopen the result before it replaces the real one
    if (!err) {
        if (save_mount_internal(TM_XFER "/trophy.img")) err = "the new image did not reopen, nothing changed";
        else {
            for (int i = 0; i < 2; i++) {
                snprintf(p, sizeof(p), "%s/%s", SAVE_MNT, names[i]);
                if (tm_slurp(p, got, sizeof(got)) != len[i] || memcmp(got, want[i], len[i]))
                    err = "the new image did not match, nothing changed";
            }
            if (save_umount_internal(1) && !err) err = "the image could not be closed, restart the console";
        }
    }
    if (!err && tm_put(TM_XFER "/trophy.img", img)) err = "a file could not be written";
    if (!g_save_mounted) { unlink(TM_XFER "/trophy.img"); unlink(TM_XFER "/trophy.img.bin"); }
    pthread_mutex_unlock(&g_save_mtx);
    return err;
}

// force: the person agreed to reset damaged files that can not be backed up first
static const char *tm_reset(const char *npwr, const char *uid, int ps4, int force) {
    char dst[PATH_MAX], f[4][128];
    if (tm_save(npwr, uid, ps4, "original") < 0 && !force) return "could not keep the original state";
    if (ps4 && !force) {
        const char *e = tm_reset4(npwr, uid);
        if (e) return e;
        tm_count(npwr, uid, ps4, "0,0,0,0");
        return NULL;
    }
    // PS5, or a damaged PS4 set the user chose to delete
    int n = tm_files(npwr, ps4, f);
    for (int i = 0; i < n; i++) {
        snprintf(dst, sizeof(dst), "/user/home/%s/%s", uid, f[i]);
        if (unlink(dst) != 0 && errno != ENOENT) return "a file could not be deleted";
    }
    // the definitions go too, so the game starts the set over like a new one
    if (ps4 || !tm_others_have(npwr, uid)) {
        if (tm_conf(npwr, ps4, 0) && !force) return "could not keep the trophy definitions";
        if (tm_remove_conf(npwr, ps4)) return "the trophy definitions could not be removed";
    }
    return tm_row(uid, npwr, ps4, NULL) ? "files reset, console count not written" : NULL;
}

// PS5 lock: undo exactly what an unlock writes (the trophy's row, its group and
// title summaries, the console's count). list = "id+grade", e.g. "37B,11S".
static const char *tm_lock(const char *npwr, const char *uid, const char *list) {
    static uint8_t raw[1 << 20], d[1 << 20];
    static const uint8_t row[8] = { 0,0,8,0,0,0,0,0x50 }, grp[8] = { 0,0,7,0,0,0,0,0xB0 }, ttl[8] = { 0,0,6,0,0,0,1,0xF0 };
    char path[PATH_MAX], tmp[PATH_MAX], grade[128] = { 0 }, gone[128] = { 0 };
    struct stat st; uint8_t hash[32]; size_t len = 0, blocks, size;
    int n[4] = { 0 }, done = 0, titles = 0, groups = 0;
    for (const char *s = list; *s; ) {
        char *end; long v = strtol(s, &end, 10);
        if (end == s || v < 0 || v > 127 || !*end || !strchr("PGSB", *end)) return "bad trophy list";
        grade[v] = *end++; s = *end == ',' ? end + 1 : end;
    }
    snprintf(path, sizeof(path), "/user/home/%s/trophy2/nobackup/data/%s/TRPTITLE.DAT", uid, npwr);
    FILE *f = fopen(path, "rb");
    if (f) { len = fread(raw, 1, sizeof(raw), f); fclose(f); }
    if (stat(path, &st) != 0 || len < 0x460 || len >= sizeof(raw) || memcmp(raw, "T2PD", 4) || (len - 0x40) % 0x420)
        return "trophy file not found or not as expected, nothing changed";
    blocks = (len - 0x40) / 0x420; size = blocks * 0x400;
    for (size_t b = 0; b < blocks; b++) {
        tm_sha256(raw + 0x40 + b * 0x420, 0x400, hash);
        if (memcmp(hash, raw + 0x440 + b * 0x420, 32)) return "checksum not as expected, nothing changed";
        memcpy(d + b * 0x400, raw + 0x40 + b * 0x420, 0x400);
    }
    for (size_t o = 0; o + 0x60 <= size; o += 16) {
        if (memcmp(d + o, row, 8)) continue;
        uint32_t id = trp_u32be(d + o + 16);
        if (id > 127 || !grade[id] || !(trp_u32be(d + o + 20) & 1)) continue;
        memset(d + o + 20, 0, 0x60 - 20);
        gone[id] = 1; done++;
        n[strchr("PGSB", grade[id]) - "PGSB"]++;
    }
    if (!done) return "nothing there is unlocked";
    for (size_t o = 0; o + 0x90 <= size; o += 16) {      // group and title summaries
        int t = !memcmp(d + o, ttl, 8), g = !memcmp(d + o, grp, 8);
        if (!t && !g) continue;
        t ? titles++ : groups++;
        uint8_t *mask = d + o + (t ? 0x80 : 0x40);
        int hit = 0;
        for (int i = 0; i < 128; i++)
            if (gone[i] && (mask[i / 8] >> (i % 8) & 1)) { mask[i / 8] &= (uint8_t)~(1 << (i % 8)); hit = 1; }
        if (!hit) continue;
        uint8_t last[8] = { 0 };                          // newest date still earned
        for (size_t r = 0; r + 0x60 <= size; r += 16) {
            if (memcmp(d + r, row, 8)) continue;
            uint32_t id = trp_u32be(d + r + 16);
            if (id < 128 && (mask[id / 8] >> (id % 8) & 1) && memcmp(d + r + 32, last, 8) > 0) memcpy(last, d + r + 32, 8);
        }
        if (t) { memcpy(d + o + 0x40, last, 8); memcpy(d + o + 0x70, last, 8); }
        else memcpy(d + o + 0x20, last, 8);
    }
    if (!titles || !groups) return "trophy file not as expected, nothing changed";
    if (tm_db_busy(uid)) return "the console database is busy, nothing changed";
    if (tm_save(npwr, uid, 0, "original") < 0) return "could not keep the original state";
    for (size_t b = 0; b < blocks; b++) {
        memcpy(raw + 0x40 + b * 0x420, d + b * 0x400, 0x400);
        tm_sha256(raw + 0x40 + b * 0x420, 0x400, raw + 0x440 + b * 0x420);
    }
    snprintf(tmp, sizeof(tmp), "%s.tm_new", path);
    f = fopen(tmp, "wb");
    int ok = f && fwrite(raw, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = 0;
    if (ok) { chown(tmp, st.st_uid, st.st_gid); chmod(tmp, st.st_mode & 07777); ok = rename(tmp, path) == 0; }
    if (!ok) { unlink(tmp); return "could not write the file, nothing changed"; }
    // the console's count
    snprintf(path, sizeof(path), "/user/home/%s/" TM_DB, uid);
    if (!file_exists(path)) return NULL;
    char *sql = sqlite3_mprintf(
        "UPDATE title_records SET unlocked_platinum_num=MAX(0,unlocked_platinum_num-%d), "
        "unlocked_gold_num=MAX(0,unlocked_gold_num-%d), unlocked_silver_num=MAX(0,unlocked_silver_num-%d), "
        "unlocked_bronze_num=MAX(0,unlocked_bronze_num-%d) WHERE titleid='20:%q';"
        "UPDATE title_records SET progress=IFNULL((unlocked_gold_num*90+unlocked_silver_num*30+unlocked_bronze_num*15)*100/"
        "(SELECT gold_num*90+silver_num*30+bronze_num*15 FROM titles t WHERE t.titleid=title_records.titleid),0) "
        "WHERE titleid='20:%q'", n[0], n[1], n[2], n[3], npwr, npwr);
    ok = !tm_db_busy(uid) && tm_db_write(uid, NULL, sql, 0) == 0;
    sqlite3_free(sql);
    return ok ? NULL : "trophies locked, console count not written";
}

#define TM_ADD(...) do { if (o < cap - 1024) o += snprintf((char *)b + o, cap - o, __VA_ARGS__); } while (0)
#define TM_STR(s) do { TM_ADD("\""); if (o < cap - 1024) o += web_json_escape(b + o, cap - o - 16, (s)); TM_ADD("\""); } while (0)

// The installed PS4 game that uses a trophy set, by its own title.
static void tm_ps4_name(const char *npwr, char *out, size_t sz) {
    snprintf(out, sz, "%s", npwr);
    DIR *d = opendir("/system_data/priv/appmeta"); if (!d) return;
    struct dirent *e; uint8_t bin[8192]; char path[PATH_MAX];
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "CUSA", 4)) continue;
        snprintf(path, sizeof(path), "/system_data/priv/appmeta/%s/npbind.dat", e->d_name);
        FILE *f = fopen(path, "rb"); if (!f) continue;
        size_t n = fread(bin, 1, sizeof(bin), f); fclose(f);
        int found = 0;
        for (size_t i = 0; i + 12 <= n && !found; i++) found = !memcmp(bin + i, npwr, 12);
        if (!found) continue;
        snprintf(path, sizeof(path), "/system_data/priv/appmeta/%s/param.sfo", e->d_name);
        f = fopen(path, "rb"); if (!f) continue;
        n = fread(bin, 1, sizeof(bin), f); fclose(f);
        if (n < 20 || memcmp(bin, "\0PSF", 4)) continue;
        uint32_t keys, data, count;
        memcpy(&keys, bin + 8, 4); memcpy(&data, bin + 12, 4); memcpy(&count, bin + 16, 4);
        for (uint32_t i = 0; i < count && 20 + (i + 1) * 16 <= n; i++) {
            const uint8_t *x = bin + 20 + i * 16;
            uint16_t key; uint32_t len, off;
            memcpy(&key, x, 2); memcpy(&len, x + 4, 4); memcpy(&off, x + 12, 4);
            if ((size_t)keys + key + 6 > n || (size_t)data + off + len > n) continue;
            if (memcmp(bin + keys + key, "TITLE", 6)) continue;
            snprintf(out, sz, "%.*s", (int)len, (const char *)bin + data + off);
        }
        break;
    }
    closedir(d);
}

// A profile's name, also for one with no PS5 trophies to read it from.
static int tm_user_name(const char *uid, char *out, size_t sz) {
    static int started = 0;
    if (!started) { started = 1; wdg_fn_call((void *)sceUserServiceInitialize, NULL, NULL, NULL, NULL, 10000); }
    memset(out, 0, sz);
    unsigned long n = strtoul(uid, NULL, 16);
    if (n) wdg_fn_call((void *)sceUserServiceGetUserName, (void *)(intptr_t)n, out, (void *)(uintptr_t)(sz - 1), NULL, 5000);
    if (!out[0]) {   // a profile that is not signed in
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "/user/home/%s/username.dat", uid);
        FILE *f = fopen(path, "rb");
        if (f) { size_t got = fread(out, 1, sz - 1, f); out[got] = 0; fclose(f); }
    }
    return out[0] != 0;
}

extern int sceRegMgrGetStr(int key, char *val, size_t size);
extern int sceRegMgrGetBin(int key, void *val, size_t size);

// The account id in the console's account slot of that name, as hex; with
// swap set, the bytes are written in reverse.
static int tm_slot_account(const char *name, int swap, char out[17]) {
    for (int slot = 0; slot < 16; slot++) {
        char n[64] = { 0 }; uint8_t id[8] = { 0 }; uint64_t any = 0;
        if (sceRegMgrGetStr(125829632 + slot * 65536, n, 32) || strcmp(n, name)) continue;
        if (sceRegMgrGetBin(125830400 + slot * 65536, id, sizeof(id))) return 0;
        memcpy(&any, id, 8);
        for (int i = 0; i < 8; i++) snprintf(out + i * 2, 3, "%02x", id[swap ? 7 - i : i]);
        return any != 0;
    }
    return 0;
}

// Profiles, console records and installed games, as JSON.
static size_t tm_records(uint8_t *b, size_t cap) {
    size_t o = 0; int first = 1;
    TM_ADD("{\"users\":[");
    DIR *home = opendir("/user/home"); struct dirent *e;
    while (home && (e = readdir(home))) {
        if (e->d_name[0] == '.') continue;
        TM_ADD("%s", first ? "" : ","); TM_STR(e->d_name); first = 0;
    }
    TM_ADD("],\"names\":{"); first = 1;
    if (home) rewinddir(home);
    while (home && (e = readdir(home))) {
        if (e->d_name[0] == '.') continue;
        char name[64];
        if (!tm_user_name(e->d_name, name, sizeof(name))) continue;
        TM_ADD("%s", first ? "" : ","); TM_STR(e->d_name); TM_ADD(":"); TM_STR(name); first = 0;
    }
    // for profiles with no PS5 trophy file to read it from; a profile that has
    // one shows which way round the console's bytes go
    int swap = 0;
    if (home) rewinddir(home);
    while (home && (e = readdir(home))) {
        char name[64], file[17], reg[17];
        if (e->d_name[0] == '.' || !tm_account(e->d_name, file) || !tm_user_name(e->d_name, name, sizeof(name))) continue;
        if (tm_slot_account(name, 1, reg) && !strcmp(reg, file)) swap = 1;
    }
    TM_ADD("},\"accounts\":{"); first = 1;
    if (home) rewinddir(home);
    while (home && (e = readdir(home))) {
        char name[64], acc[17];
        if (e->d_name[0] == '.' || !tm_user_name(e->d_name, name, sizeof(name)) || !tm_slot_account(name, swap, acc)) continue;
        TM_ADD("%s", first ? "" : ","); TM_STR(e->d_name); TM_ADD(":"); TM_STR(acc); first = 0;
    }
    TM_ADD("},\"rows\":["); first = 1;
    if (home) rewinddir(home);
    while (home && (e = readdir(home))) {
        if (e->d_name[0] == '.') continue;
        char db[PATH_MAX];
        snprintf(db, sizeof(db), "/user/home/%s/" TM_DB, e->d_name);
        if (tm_db_busy(e->d_name)) continue;
        sqlite3 *h = NULL; sqlite3_stmt *q = NULL;
        if (sqlite3_open_v2(db, &h, SQLITE_OPEN_READONLY, 0) == SQLITE_OK &&
            sqlite3_prepare_v2(h, "SELECT t.titleid, t.name, t.platinum_num+t.gold_num+t.silver_num+t.bronze_num, "
                "IFNULL(r.unlocked_platinum_num+r.unlocked_gold_num+r.unlocked_silver_num+r.unlocked_bronze_num,0), "
                "r.time_last_update, (SELECT nptitleid FROM id_bindings x WHERE x.titleid=t.titleid), r.progress "
                "FROM titles t LEFT JOIN title_records r ON r.titleid=t.titleid", -1, &q, 0) == SQLITE_OK)
            while (sqlite3_step(q) == SQLITE_ROW) {
                const char *c[7];
                for (int i = 0; i < 7; i++) { c[i] = (const char *)sqlite3_column_text(q, i); if (!c[i]) c[i] = ""; }
                TM_ADD("%s{\"u\":", first ? "" : ","); TM_STR(e->d_name); first = 0;
                TM_ADD(",\"key\":"); TM_STR(c[0]); TM_ADD(",\"name\":"); TM_STR(c[1]);
                TM_ADD(",\"total\":%d,\"earned\":%d,\"updated\":", atoi(c[2]), atoi(c[3])); TM_STR(c[4]);
                TM_ADD(",\"title\":"); TM_STR(c[5]); TM_ADD(",\"progress\":%d}", atoi(c[6]));
            }
        sqlite3_finalize(q);
        // PS4 games the console has not put in its database yet (first played since the last boot)
        sqlite3_stmt *has = NULL;
        if (sqlite3_prepare_v2(h, "SELECT 1 FROM titles WHERE titleid=?", -1, &has, 0) != SQLITE_OK) has = NULL;
        char base[PATH_MAX];
        snprintf(base, sizeof(base), "/user/home/%s/trophy/data", e->d_name);
        DIR *td = opendir(base); struct dirent *t;
        while (td && (t = readdir(td))) {
            if (!trophy_npwr_ok(t->d_name)) continue;
            char img[PATH_MAX], key[24], name[256];
            snprintf(img, sizeof(img), "%s/%s/trophy.img", base, t->d_name);
            if (!file_exists(img)) continue;
            snprintf(key, sizeof(key), "10:%s", t->d_name);
            if (has) {
                sqlite3_reset(has);
                sqlite3_bind_text(has, 1, key, -1, SQLITE_TRANSIENT);
                if (sqlite3_step(has) == SQLITE_ROW) continue;
            }
            tm_ps4_name(t->d_name, name, sizeof(name));
            TM_ADD("%s{\"u\":", first ? "" : ","); TM_STR(e->d_name); first = 0;
            TM_ADD(",\"key\":"); TM_STR(key); TM_ADD(",\"name\":"); TM_STR(name);
            TM_ADD(",\"total\":0,\"earned\":0,\"updated\":\"\",\"title\":\"\"}");
        }
        if (td) closedir(td);
        sqlite3_finalize(has); sqlite3_close(h);
    }
    if (home) closedir(home);
    TM_ADD("],\"installed\":{"); first = 1;
    static const char *const roots[] = { "/user/app", "/mnt/ext0/user/app", "/mnt/ext1/user/app" };
    for (int r = 0; r < 3; r++) {
        DIR *d = opendir(roots[r]);
        while (d && (e = readdir(d))) {
            int pp = !strncmp(e->d_name, "PPSA", 4);
            if (strlen(e->d_name) != 9 || (!pp && strncmp(e->d_name, "CUSA", 4))) continue;
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s", roots[r], e->d_name);
            DIR *g = opendir(path); struct dirent *x; int n = 0;
            while (g && (x = readdir(g))) if (x->d_name[0] != '.') n++;
            if (g) closedir(g);
            if (!n) continue;   // left over after deleting
            snprintf(path, sizeof(path), "/system_data/priv/appmeta/%s/%s", e->d_name,
                     pp ? "trophy2/npbind.dat" : "npbind.dat");
            // A game can list several trophy sets; their order is the set's label.
            uint8_t bin[4096]; char ids[16][13]; int cnt = 0;
            FILE *fp = fopen(path, "rb");
            size_t sz = fp ? fread(bin, 1, sizeof(bin), fp) : 0;
            if (fp) fclose(fp);
            for (size_t i = 0; i + 12 <= sz && cnt < 16; i++) {
                if (memcmp(bin + i, "NPWR", 4)) continue;
                char id[13]; memcpy(id, bin + i, 12); id[12] = 0;
                if (!trophy_npwr_ok(id)) continue;
                int dup = 0;
                for (int k = 0; k < cnt; k++) dup |= !strcmp(ids[k], id);
                if (dup) continue;
                strcpy(ids[cnt], id);
                TM_ADD("%s\"%s\":[\"%s\",%d]", first ? "" : ",", id, e->d_name, cnt);
                first = 0; cnt++;
            }
        }
        if (d) closedir(d);
    }
    TM_ADD("}}");
    return o;
}

// Browser fullscreen. The layout only changes for a browser opened afterwards, so: go to the
// home screen, run the patch through the ELF loader, then reopen the page.
#include "fullscreen_blob.h"
int sceKernelLoadStartModule(const char *, size_t, const void *, uint32_t, void *, int *);
int sceSystemServiceLaunchWebBrowser(const char *, void *);
static int g_full_busy;

static void tm_go_home(void) {
    struct { uint32_t size; int user; } param = { sizeof(param), 0 };
    int priority = 256;
    sceUserServiceInitialize(&priority);
    int mod = sceKernelLoadStartModule("/system_ex/common_ex/lib/libSceShellUIUtil.sprx", 0, NULL, 0, NULL, NULL);
    if (mod < 0) return;
    int (*init)(void) = (void *)kernel_dynlib_dlsym(-1, (uint32_t)mod, "sceShellUIUtilInitialize");
    int (*launch)(const char *, void *) = (void *)kernel_dynlib_dlsym(-1, (uint32_t)mod, "sceShellUIUtilLaunchByUri");
    if (!init || !launch || init() < 0 || sceUserServiceGetForegroundUser(&param.user) < 0) return;
    launch("pshomeui:navigateToHome?bootCondition=psButton", &param);
}

static void *tm_full_thread(void *arg) {
    int restore = arg != NULL, port = 2727, ran = 0;
    // every step and the patch's own output, for when it does not work
    FILE *log = fopen("/data/trophy_manager/state/fullscreen.log", "w");
    if (log) { fprintf(log, "%s, firmware 0x%08x\n", restore ? "restore" : "fullscreen", kernel_get_fw_version()); fflush(log); }
    usleep(250000);   // let the reply reach the page first
    tm_go_home();
    usleep(1000000);
    const unsigned char *elf = restore ? g_full1 : g_full0;
    size_t len = restore ? sizeof(g_full1) : sizeof(g_full0), sent = 0;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(9021); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int up = s >= 0 && !connect(s, (struct sockaddr *)&a, sizeof(a));
    if (log) { fprintf(log, "ELF loader on 9021: %s (errno %d)\n", up ? "connected" : "no connection", up ? 0 : errno); fflush(log); }
    if (up) {
        while (sent < len) {
            ssize_t w = send(s, elf + sent, len - sent, 0);
            if (w <= 0) break;
            sent += (size_t)w;
        }
        ran = sent == len;
        shutdown(s, SHUT_WR);
        // the loader closes the connection when the patch exits
        struct timeval tv = { 60, 0 };
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        if (log) { fprintf(log, "sent %zu of %zu bytes, patch output:\n", sent, len); fflush(log); }
        char out[512]; ssize_t got;
        while ((got = recv(s, out, sizeof(out), 0)) > 0)
            if (log) { fwrite(out, 1, (size_t)got, log); fflush(log); }
        if (log) fprintf(log, "\nloader closed (%s)\n", got ? strerror(errno) : "done");
    }
    if (s >= 0) close(s);
    if (!ran) send_notification("Fullscreen needs the ELF loader on port 9021");
    FILE *f = fopen("/data/trophy_manager/state/webport.txt", "r");
    if (f) { if (fscanf(f, "%d", &port) != 1) port = 2727; fclose(f); }
    char url[48];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/", port);
    int opened = sceSystemServiceLaunchWebBrowser(url, NULL);
    if (log) { fprintf(log, "reopen %s: 0x%08x\n", url, opened); fclose(log); }
    g_full_busy = 0;
    return NULL;
}

// Progress of the PS5 trophies that count up: "id current target" lines. The
// target is in the set's definitions, the current value in the profile's
// stats.dat: 0x40 header, then 0x400 data blocks each followed by 0x20 bytes.
static uint32_t tm_be(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static size_t tm_progress(const char *npwr, const char *uid, char *out, size_t cap) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "/user/trophy2/nobackup/conf/%s/TROPHY.UCP", npwr);
    uint8_t *conf = NULL; size_t clen = 0;
    if (ucp_extract(path, "tropconf.json", &conf, &clen) != 0) return 0;
    trop_ent_t *t = malloc(256 * sizeof(*t));
    int n = t ? tropconf_parse(conf, clen, t, 256) : 0;
    free(conf);

    snprintf(path, sizeof(path), "/user/home/%s/np_uds/nobackup/stats/%s/stats.dat", uid, npwr);
    uint8_t *d = malloc(1 << 20); size_t len = 0;
    FILE *fp = d ? fopen(path, "rb") : NULL;
    if (fp) {
        uint8_t block[0x420]; size_t got;
        if (fread(block, 1, 0x40, fp) == 0x40 && !memcmp(block, "USPD", 4))
            while (len + 0x400 <= (1 << 20) && (got = fread(block, 1, sizeof(block), fp)) > 0) {
                size_t part = got < 0x400 ? got : 0x400;
                memcpy(d + len, block, part);
                len += part;
            }
        fclose(fp);
    }
    // the section table at 0x200: the index, then the local and synced values
    size_t index = 0, end = 0, sec[2] = { 0, 0 };
    if (len > 0x240) {
        index = tm_be(d + 0x204); end = tm_be(d + 0x20c);
        sec[0] = tm_be(d + 0x214); sec[1] = tm_be(d + 0x21c);
    }
    if (end > len || index > end || sec[0] + 16 > len || memcmp(d + index, "INDX", 4)) end = 0;

    size_t o = 0;
    for (int i = 0; i < n && o + 64 < cap; i++) {
        if (!t[i].prog || t[i].statid < 0) continue;
        uint32_t value = 0;
        for (size_t h = index; end && h + 0x30 <= end; h += 16) {
            if (tm_be(d + h) != (uint32_t)t[i].statid || tm_be(d + h + 4) || tm_be(d + h + 8) >= 0x100) continue;
            size_t at = tm_be(d + h + 0x2c);
            for (int k = 0; k < 2; k++) {   // local first: it is the newer one
                size_t v = sec[k] + at;
                if (v + 12 <= len && d[v] == 'i' && tm_be(d + v + 4) == 4) { value = tm_be(d + v + 8); break; }
            }
            break;
        }
        o += snprintf(out + o, cap - o, "%d %u %d\n", t[i].id, value, t[i].target);
    }
    free(d); free(t);
    return o;
}

// Whether /mnt/usbN holds a drive that can be written. The folders also exist
// with nothing plugged in, so only a real mount point counts.
static int tm_usb(int i, struct statfs *fs) {
    char p[32];
    snprintf(p, sizeof(p), "/mnt/usb%d", i);
    return statfs(p, fs) == 0 && !strcmp(fs->f_mntonname, p) && !(fs->f_flags & MNT_RDONLY);
}

// "number|free bytes|total bytes" for every drive
static size_t tm_usb_list(char *out, size_t cap) {
    size_t o = 0; out[0] = 0;
    for (int i = 0; i < 8 && o + 80 < cap; i++) {
        struct statfs fs;
        if (tm_usb(i, &fs))
            o += snprintf(out + o, cap - o, "%d|%llu|%llu\n", i,
                          (unsigned long long)(fs.f_bavail > 0 ? fs.f_bavail : 0) * fs.f_bsize,
                          (unsigned long long)fs.f_blocks * fs.f_bsize);
    }
    return o;
}

// Backups on a USB drive are zips, the same as an export, all in one folder.
static int tm_usb_path(int drive, const char *file, char *out, size_t sz) {
    struct statfs fs;
    size_t l = strlen(file);
    if (drive < 0 || drive > 7 || !tm_usb(drive, &fs)) return 0;
    if (l < 5 || file[0] == '.' || strpbrk(file, "/\\|\r\n") || strcmp(file + l - 4, ".zip")) return 0;
    snprintf(out, sz, "/mnt/usb%d/trophy_manager/backups/%s", drive, file);
    return 1;
}

// "drive|size|file" for every backup zip on every drive
static size_t tm_usb_backups(char *out, size_t cap) {
    size_t o = 0; out[0] = 0;
    for (int i = 0; i < 8; i++) {
        struct statfs fs;
        char dir[64];
        if (!tm_usb(i, &fs)) continue;
        snprintf(dir, sizeof(dir), "/mnt/usb%d/trophy_manager/backups", i);
        DIR *d = opendir(dir); struct dirent *e;
        while (d && (e = readdir(d)) && o + 400 < cap) {
            char p[PATH_MAX]; struct stat st;
            if (!tm_usb_path(i, e->d_name, p, sizeof(p)) || stat(p, &st) != 0) continue;
            o += snprintf(out + o, cap - o, "%d|%lld|%s\n", i, (long long)st.st_size, e->d_name);
        }
        if (d) closedir(d);
    }
    return o;
}

static const char *tm_usb_put(int drive, const char *file, const uint8_t *data, size_t len) {
    char p[PATH_MAX], tmp[PATH_MAX], dir[64];
    if (!tm_usb_path(drive, file, p, sizeof(p))) return "that USB drive is not plugged in";
    snprintf(dir, sizeof(dir), "/mnt/usb%d/trophy_manager", drive); mkdir(dir, 0777);
    snprintf(dir, sizeof(dir), "/mnt/usb%d/trophy_manager/backups", drive); mkdir(dir, 0777);
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE *f = fopen(tmp, "wb");
    int ok = f && fwrite(data, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = 0;
    if (ok && rename(tmp, p) != 0) ok = 0;
    if (!ok) unlink(tmp);
    sync();
    return ok ? NULL : "could not write to the USB drive (full or write protected?)";
}

// deletes a backup, and the folders once nothing is left in them
static const char *tm_usb_delete(int drive, const char *file) {
    char p[PATH_MAX], dir[64];
    if (!tm_usb_path(drive, file, p, sizeof(p))) return "that USB drive is not plugged in";
    if (unlink(p) != 0) return "could not delete the backup";
    snprintf(dir, sizeof(dir), "/mnt/usb%d/trophy_manager/backups", drive); rmdir(dir);
    snprintf(dir, sizeof(dir), "/mnt/usb%d/trophy_manager", drive); rmdir(dir);
    sync();
    return NULL;
}

static void tm_reply(int cs, int code, int rtype, const void *body, size_t len, const char *type) {
    char h[256];
    int n = snprintf(h, sizeof(h), "HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "X-R: %d\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", code, type, len, rtype);
    send_all(cs, h, n);
    if (len) send_all(cs, body, len);
}
static void tm_text(int cs, const char *err) {   // NULL = success
    tm_reply(cs, err ? 409 : 200, 0, err ? err : "ok", err ? strlen(err) : 2, "text/plain");
}

static void tm_arg(const char *q, const char *k, char *out, size_t sz) {
    out[0] = 0;
    for (const char *p = q; p && *p; p = strchr(p, '&'), p = p ? p + 1 : p) {
        size_t kl = strlen(k);
        if (!strncmp(p, k, kl) && p[kl] == '=') {
            size_t n = strcspn(p + kl + 1, "&");
            if (n >= sz) n = sz - 1;
            memcpy(out, p + kl + 1, n); out[n] = 0; web_urldecode(out); return;
        }
    }
}

#include "webpage.h"

// Every unlock, lock and PS4 read, with its start, so a stuck one shows too.
static void tm_log(const char *cmd, long secs, int type, const char *reply, uint32_t len) {
    FILE *f = fopen(TM_ROOT "/logs/requests.log", "a");
    if (!f) return;
    time_t now = time(NULL); char when[32]; struct tm tmv;
    gmtime_r(&now, &tmv); strftime(when, sizeof(when), "%F %T", &tmv);
    if (type < 0) fprintf(f, "%s UTC start %.80s\n", when, cmd);
    else {
        fprintf(f, "%s UTC end   %.80s (%ld s, type=%d, %u bytes)\n", when, cmd, secs, type, len);
        if (len <= 4000) fprintf(f, "%.*s\n", (int)len, reply);
        else fprintf(f, "%.600s\n...\n%.*s\n", reply, 1500, reply + len - 1500);
    }
    fclose(f);
}

static void web_serve_one(int cs) {
    struct timeval tv = {10, 0};
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char req[8192]; int n = 0; char *body = NULL;
    while (n < (int)sizeof(req) - 1 && !body) {
        int r = recv(cs, req + n, sizeof(req) - 1 - n, 0);
        if (r <= 0) { close(cs); return; }
        n += r; req[n] = 0;
        body = strstr(req, "\r\n\r\n");
    }
    if (!body) { close(cs); return; }
    *body = 0; body += 4;
    char method[8] = "", target[1024] = "";
    sscanf(req, "%7s %1023s", method, target);
    if (!strcmp(method, "GET") && (!strcmp(target, "/icon.png") || !strcmp(target, "/favicon.ico"))) {
        tm_reply(cs, 200, 0, g_trophy_icon_png, g_trophy_icon_png_len, "image/png");
        close(cs); return;
    }
    if (!strcmp(method, "GET")) {   // the page, however the browser asks for it
        tm_reply(cs, 200, 0, g_webui_html, strlen(g_webui_html), "text/html; charset=utf-8");
        close(cs); return;
    }
    // Only this page sends the header, and only by address (no DNS rebinding).
    const char *host = strcasestr(req, "\r\nHost: ");
    if (host) { host += 8; if (strncmp(host, "localhost", 9) &&
        !strchr("\r", host[strspn(host, "0123456789.:")])) { close(cs); return; } }
    if (strcmp(method, "POST") || !strcasestr(req, "\r\nX-TM:")) {
        tm_reply(cs, 404, 0, "", 0, "text/plain"); close(cs); return;
    }
    const char *cl = strcasestr(req, "\r\nContent-Length:");
    size_t len = cl ? strtoul(cl + 17, NULL, 10) : 0;
    if (len > TM_MAX) { close(cs); return; }
    uint8_t *data = malloc(len + 1), *out = malloc(TM_MAX);
    size_t have = (size_t)(req + n - body);
    if (have > len) have = len;
    if (data) memcpy(data, body, have);
    while (data && have < len) {
        ssize_t r = recv(cs, data + have, len - have, 0);
        if (r <= 0) break;
        have += r;
    }
    if (!data || !out || have != len) goto done;
    data[len] = 0;

    char *q = strchr(target, '?'); if (q) *q++ = 0;
    char npwr[24], uid[16], name[32], file[128], ps[4];
    tm_arg(q, "n", npwr, sizeof(npwr)); tm_arg(q, "u", uid, sizeof(uid));
    tm_arg(q, "b", name, sizeof(name)); tm_arg(q, "f", file, sizeof(file));
    tm_arg(q, "p", ps, sizeof(ps));
    int ps4 = ps[0] == '4';

    if (!strcmp(target, "/op")) {
        char c[8]; tm_arg(q, "c", c, sizeof(c));
        int op = (int)strtol(c, NULL, 16); uint8_t rtype = 0;
        if (op != 0x36 && op != 0x37 && op != 0x44 && op != 0x80 && op != 0x81 && op != 0x82) goto done;
        // One at a time: these hook into a running process.
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        int hooks = op == 0x82 || op == 0x37 || op == 0x44;
        if (hooks) pthread_mutex_lock(&lock);
        if (op == 0x82) tm_log((char *)data, 0, -1, "", 0);
        time_t t0 = time(NULL);
        uint32_t got = web_exec((uint8_t)op, (const char *)data, (uint32_t)len, &rtype, out, TM_MAX);
        if (op == 0x82) tm_log((char *)data, (long)(time(NULL) - t0), rtype, (char *)out, got);
        if (hooks) pthread_mutex_unlock(&lock);
        tm_reply(cs, 200, rtype, out, got, "application/octet-stream");
        goto done;
    }
    if (!strcmp(target, "/records")) {
        size_t o = tm_records(out, TM_MAX);
        tm_reply(cs, 200, 0, out, o, "application/json");
        goto done;
    }
    if (!strcmp(target, "/stop")) {
        tm_text(cs, NULL);
        pthread_t t;
        if (!pthread_create(&t, NULL, tm_stop_thread, NULL)) pthread_detach(t);
        goto done;
    }
    if (!strcmp(target, "/full")) {
        char r[4] = "";
        tm_arg(q, "r", r, sizeof(r));
        pthread_t t;
        tm_text(cs, NULL);
        if (!g_full_busy) {
            g_full_busy = 1;
            if (!pthread_create(&t, NULL, tm_full_thread, r[0] == '1' ? (void *)1 : NULL)) pthread_detach(t);
            else g_full_busy = 0;
        }
        goto done;
    }
    if (!strcmp(target, "/now")) {   // the console's clock, seconds since 1970
        char t[24]; int l = snprintf(t, sizeof(t), "%lld", (long long)time(NULL));
        tm_reply(cs, 200, 0, t, l, "text/plain");
        goto done;
    }
    if (!strcmp(target, "/allbackups")) {
        tm_reply(cs, 200, 0, out, tm_all_backups((char *)out, 60000), "text/plain");
        goto done;
    }
    if (!strcmp(target, "/usb")) {   // empty when no drive is plugged in
        char list[700];
        size_t l = tm_usb_list(list, sizeof(list));
        tm_reply(cs, 200, 0, list, l, "text/plain");
        goto done;
    }
    if (!strncmp(target, "/usb", 4)) {
        char d[4] = "", zip[200] = "", p[PATH_MAX];
        tm_arg(q, "d", d, sizeof(d));
        tm_arg(q, "f", zip, sizeof(zip));
        int drive = d[0] >= '0' && d[0] <= '7' ? d[0] - '0' : -1;
        if (!strcmp(target, "/usblist")) {
            tm_reply(cs, 200, 0, out, tm_usb_backups((char *)out, 60000), "text/plain");
        } else if (!strcmp(target, "/usbput")) {
            tm_text(cs, tm_usb_put(drive, zip, data, len));
        } else if (!strcmp(target, "/usbdel")) {
            tm_text(cs, tm_usb_delete(drive, zip));
        } else if (!strcmp(target, "/usbget")) {
            FILE *fp = tm_usb_path(drive, zip, p, sizeof(p)) ? fopen(p, "rb") : NULL;
            size_t got = fp ? fread(out, 1, TM_MAX, fp) : 0;
            if (fp) fclose(fp);
            tm_reply(cs, got ? 200 : 404, 0, out, got, "application/zip");
        }
        goto done;
    }
    // Everything below takes ids that end up in paths.
    if (!trophy_npwr_ok(npwr)) goto done;
    if (!strcmp(target, "/trp")) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "/user/trophy/conf/%s/TROPHY.TRP", npwr);
        FILE *fp = fopen(p, "rb");
        size_t got = fp ? fread(out, 1, TM_MAX, fp) : 0;
        if (fp) fclose(fp);
        tm_reply(cs, got ? 200 : 404, 0, out, got, "application/octet-stream");
        goto done;
    }
    if (!strcmp(target, "/conf")) {
        tm_text(cs, tm_conf(npwr, ps4, 1) ? "trophy definitions not written" : NULL);
        goto done;
    }
    if (strlen(uid) != 8 || strspn(uid, "0123456789abcdefABCDEF") != 8) goto done;
    if (strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(name)) goto done;

    if (!strcmp(target, "/progress")) {
        tm_reply(cs, 200, 0, out, tm_progress(npwr, uid, (char *)out, 16000), "text/plain");
        goto done;
    }
    if (!strcmp(target, "/save") && name[0]) {
        int r = tm_save(npwr, uid, ps4, name);
        tm_text(cs, r < 0 ? "backup failed (restart the console if its database is busy)"
                  : r == 0 ? "no trophy data yet, nothing to save" : NULL);
    } else if (!strcmp(target, "/delete") && name[0]) {
        char dir[PATH_MAX], p[PATH_MAX];
        tm_bakdir(dir, sizeof(dir), npwr, uid, name);
        DIR *d = opendir(dir); struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(p, sizeof(p), "%s/%s", dir, e->d_name); unlink(p);
        }
        if (d) closedir(d);
        int gone = rmdir(dir) == 0;
        if (gone) tm_rmparent(dir);
        tm_text(cs, gone ? NULL : "could not delete the backup");
    } else if (!strcmp(target, "/restore") && name[0]) {
        tm_text(cs, tm_restore(npwr, uid, ps4, name));
    } else if (!strcmp(target, "/lock") && !ps4) {
        char list[1200];
        snprintf(list, sizeof(list), "%.*s", (int)(len < sizeof(list) ? len : sizeof(list) - 1), (const char *)data);
        tm_text(cs, tm_lock(npwr, uid, list));
    } else if (!strcmp(target, "/count")) {
        char list[48] = ""; tm_arg(q, "c", list, sizeof(list));
        tm_text(cs, tm_count(npwr, uid, ps4, list));
    } else if (!strcmp(target, "/row") && name[0]) {
        // one game's entry, taken from a database uploaded to that backup folder
        char p[PATH_MAX];
        tm_bakdir(p, sizeof(p), npwr, uid, name);
        strncat(p, "/tracker.db", sizeof(p) - strlen(p) - 1);
        tm_text(cs, !file_exists(p) || tm_row(uid, npwr, ps4, p) ? "console count not written" : NULL);
    } else if (!strcmp(target, "/reset")) {
        char force[4] = "";
        tm_arg(q, "x", force, sizeof(force));
        tm_text(cs, tm_reset(npwr, uid, ps4, force[0] == '1'));
    } else if (!strcmp(target, "/backups")) {
        char dir[PATH_MAX]; size_t o = 0;
        tm_bakdir(dir, sizeof(dir), npwr, uid, NULL);
        DIR *d = opendir(dir); struct dirent *e;
        while (d && (e = readdir(d)) && o < 60000)
            if (e->d_name[0] != '.') o += snprintf((char *)out + o, 300, "%s\n", e->d_name);
        if (d) closedir(d);
        tm_reply(cs, 200, 0, out, o, "text/plain");
    } else if ((!strcmp(target, "/file") || !strcmp(target, "/put")) && name[0]) {
        // only the set's own file names are accepted
        char f[4][128], flat[128], dir[PATH_MAX], p[PATH_MAX];
        int cnt = tm_files(npwr, ps4, f), ok = !strcmp(file, "tracker.db");
        for (int i = 0; i < cnt; i++) { tm_flat(flat, sizeof(flat), f[i]); ok |= !strcmp(file, flat); }
        ok |= !strcmp(target, "/put") && !strcmp(file, "clear");
        if (!ok) goto done;
        tm_bakdir(dir, sizeof(dir), npwr, uid, name);
        snprintf(p, sizeof(p), "%s/%s", dir, file);
        if (!strcmp(file, "clear")) {
            for (int i = 0; i < cnt; i++) { tm_flat(flat, sizeof(flat), f[i]);
                snprintf(p, sizeof(p), "%s/%s", dir, flat); unlink(p); }
            snprintf(p, sizeof(p), "%s/tracker.db", dir); unlink(p);
            tm_text(cs, NULL);
        } else if (!strcmp(target, "/put")) {
            if (!strcmp(name, "original")) goto done;
            tm_mkparent(dir);
            mkdir(dir, 0700);
            FILE *fp = fopen(p, "wb");
            int w = fp && fwrite(data, 1, len, fp) == len;
            if (fp && fclose(fp) != 0) w = 0;
            tm_text(cs, w ? NULL : "upload failed");
        } else {
            FILE *fp = fopen(p, "rb");
            size_t got = fp ? fread(out, 1, TM_MAX, fp) : 0;
            if (fp) fclose(fp);
            tm_reply(cs, fp ? 200 : 404, 0, out, got, "application/octet-stream");
        }
    }
done:
    free(data); free(out); close(cs);
}
