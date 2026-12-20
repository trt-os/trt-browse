// trt-browse: the file manager. A window with a toolbar, the current folder's path, a status line and a list of its entries
// (folders first, then files, each sorted by name; folders end in /, programs in *, symbolic links in @; the size is on the right).
// Needs trtos_wm (run alone it exits 1). Click an entry to select it (the status line shows its type, permissions and exact size);
// click the selected folder again, or press Enter or Right, to go into it. Up and Down move the selection, Left or Backspace go to
// the parent folder, Delete deletes. Toolbar: ".." parent folder, NEW makes a folder (newdir, newdir2, ...), DEL deletes the selected
// entry (it asks for a second click, or a second Delete; folders go with everything in them), COPY and CUT remember the selected entry,
// PASTE puts it in the current folder (under another name if that one is taken: name-copy, name-copy2, ...) and ^ / V scroll a page.
// Moving between mounts is a copy followed by a delete, as rename cannot cross them. There is no text input in the toolkit yet,
// so no rename; nothing is opened (a normal window cannot ask the WM to start programs).
#include "trtos_trtui.h"
#include "trtos_wm.h"

#define MAX_ROWS 24          // row buttons; as many as fit in the window are shown (a window is at most 300 pixels high)
#define MAX_ENTRIES 256      // entries kept for a folder; more are left out and the status line says so
#define NAME_MAX 64
#define PATH_MAX 256
#define MAX_DEPTH 12         // deepest folder nesting copied or deleted
#define S_IFMT 0170000
#define S_IFDIR 0040000
#define S_IFLNK 0120000
#define S_IFREG 0100000

struct stat_buf { uint32_t ino, mode, nlink, uid, gid, size, mtime, rdev; };   // docs/abi.md
struct entry {
    char name[NAME_MAX];
    uint8_t dir, link, known;       // dir: a folder (or a link to one); known: mode and size below have been read
    uint32_t mode, size;
};

static struct entry entries[MAX_ENTRIES];
static int count, truncated;
static char cwd[PATH_MAX] = "/";
static int top, sel = -1;           // first entry shown; selected entry (-1 none)
static int rows = 1, cols = 24;     // rows and text columns that fit the window
static char msg[TRTOS_TRTUI_TEXT];  // what the status line says until the next action; empty: describe the selection
static char clip[PATH_MAX];         // COPY / CUT: path of the entry to paste, or empty
static int clip_cut;
static int armed;                   // DEL was pressed once: the next DEL deletes sel
static trtos_trtui_widget *w_path, *w_status, *row[MAX_ROWS], *b_del;
static int row_slot[MAX_ROWS];      // row_slot[i] == i: what a row's click handler gets
static char cbuf[4096];             // file copying

enum { T_UP, T_NEW, T_DEL, T_COPY, T_CUT, T_PASTE, T_PGUP, T_PGDN, T_COUNT };
static const char *const tool_label[T_COUNT] = {"..", "NEW", "DEL", "COPY", "CUT", "PASTE", "^", "V"};
static int tool_id[T_COUNT];

// ---- strings (no libc) ----
static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int scmp(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return (unsigned char)*a - (unsigned char)*b; }
static void scopy(char *dst, int cap, const char *src) { int i = 0; for (; src[i] && i < cap - 1; i++) dst[i] = src[i]; dst[i] = 0; }
static int starts(const char *s, const char *prefix) { while (*prefix) if (*s++ != *prefix++) return 0; return 1; }
static void sadd(char *dst, int cap, const char *src) { int n = slen(dst); scopy(dst + n, cap - n, src); }
static void uadd(char *dst, int cap, uint32_t v) {
    char t[12];
    int n = 0;
    do { t[n++] = '0' + v % 10; v /= 10; } while (v);
    char out[12];
    for (int i = 0; i < n; i++) out[i] = t[n - 1 - i];
    out[n] = 0;
    sadd(dst, cap, out);
}
// dir + "/" + name into out (PATH_MAX): 0, or -ENAMETOOLONG
static int join(char *out, const char *dir, const char *name) {
    int n = slen(dir);
    if (n + 1 + slen(name) >= PATH_MAX) return -TRTOS_ENAMETOOLONG;
    scopy(out, PATH_MAX, dir);
    if (n > 1) out[n++] = '/';
    else n = 1;                                     // dir is "/"
    scopy(out + n, PATH_MAX - n, name);
    return 0;
}
static const char *base_of(const char *path) { const char *b = path; for (; *path; path++) if (*path == '/') b = path + 1; return b; }

static const char *errname(int e) {
    switch (-e) {
    case TRTOS_EPERM: return "NOT PERMITTED";
    case TRTOS_ENOENT: return "NOT FOUND";
    case TRTOS_EACCES: return "ACCESS DENIED";
    case TRTOS_EBUSY: return "BUSY";
    case TRTOS_EEXIST: return "EXISTS";
    case TRTOS_EXDEV: return "OTHER MOUNT";
    case TRTOS_ENOTDIR: return "NOT A FOLDER";
    case TRTOS_EISDIR: return "IS A FOLDER";
    case TRTOS_ENOSPC: return "NO SPACE";
    case TRTOS_ENAMETOOLONG: return "NAME TOO LONG";
    case TRTOS_ENOTEMPTY: return "NOT EMPTY";
    case TRTOS_EINVAL: return "INVALID";
    default: return "I/O ERROR";
    }
}
static void say(const char *s) { scopy(msg, sizeof msg, s); }
static void say_err(const char *what, const char *name, int e) {
    msg[0] = 0;
    sadd(msg, sizeof msg, what);
    sadd(msg, sizeof msg, ": ");
    sadd(msg, sizeof msg, errname(e));
    if (name) { sadd(msg, sizeof msg, " "); sadd(msg, sizeof msg, name); }
}

// ---- files ----
static int do_stat(const char *path, int follow, struct stat_buf *st) {
    return SYS4(fstatat, TRTOS_AT_FDCWD, path, st, follow ? 0 : TRTOS_AT_SYMLINK_NOFOLLOW);
}
static int exists(const char *path) { struct stat_buf st; return do_stat(path, 0, &st) >= 0; }

static int before(const struct entry *a, const char *name, int dir) {   // does an entry (name, dir) sort before a?
    if (a->dir != dir) return dir > a->dir;
    return scmp(name, a->name) < 0;
}
static void add_entry(const char *name, int type) {
    struct entry e = {.dir = type == 4};
    if (type == 10) {                               // a link: remember that, and whether it leads to a folder
        struct stat_buf st;
        char path[PATH_MAX];
        e.link = 1;
        if (join(path, cwd, name) == 0 && do_stat(path, 1, &st) >= 0 && (st.mode & S_IFMT) == S_IFDIR) e.dir = 1;
    }
    scopy(e.name, NAME_MAX, name);
    int k = count++;
    for (; k > 0 && before(&entries[k - 1], name, e.dir); k--) entries[k] = entries[k - 1];
    entries[k] = e;
}
// Reads the folder at path into entries. On failure returns -errno and leaves the old listing.
static int load_dir(const char *path) {
    int fd = SYS4(openat, TRTOS_AT_FDCWD, path, TRTOS_O_RDONLY | TRTOS_O_DIRECTORY, 0);
    if (fd < 0) return fd;
    static char buf[2048];
    scopy(cwd, PATH_MAX, path);                     // add_entry resolves links against the folder being read
    count = truncated = 0;
    for (int n; (n = SYS(getdents64, fd, buf, sizeof buf)) > 0;)
        for (int off = 0; off < n;) {               // linux_dirent64: ino 8, off 8, reclen 2, type 1, name
            uint16_t reclen;
            __builtin_memcpy(&reclen, buf + off + 16, 2);
            const char *name = buf + off + 19;
            int len = slen(name);
            if (scmp(name, ".") && scmp(name, "..") && len < NAME_MAX) {
                if (count == MAX_ENTRIES) truncated = 1;
                else add_entry(name, (unsigned char)buf[off + 18]);
            }
            off += reclen ? reclen : n;
        }
    SYS(close, fd, 0, 0);
    return 0;
}

static void stat_entry(int i) {                     // size and mode of an entry, once
    struct entry *e = &entries[i];
    struct stat_buf st;
    char path[PATH_MAX];
    if (e->known) return;
    e->known = 1;
    if (join(path, cwd, e->name) == 0 && do_stat(path, 0, &st) >= 0) { e->mode = st.mode; e->size = st.size; }
}

// ---- what the window shows ----
static void size_text(char *out, int cap, uint32_t v) {
    out[0] = 0;
    if (v < 1024) { uadd(out, cap, v); sadd(out, cap, " B"); }
    else if (v < 1024 * 1024) { uadd(out, cap, v / 1024); sadd(out, cap, " K"); }
    else { uadd(out, cap, v / (1024 * 1024)); sadd(out, cap, " M"); }
}
static void row_text(int i, char *out) {            // name on the left, size on the right, cols characters wide
    struct entry *e = &entries[i];
    char name[NAME_MAX + 2], size[16] = "";
    stat_entry(i);
    scopy(name, sizeof name, e->name);
    if (e->link) sadd(name, sizeof name, "@");
    else if (e->dir) sadd(name, sizeof name, "/");
    else if (e->mode & 0111) sadd(name, sizeof name, "*");
    if (!e->dir) size_text(size, sizeof size, e->size);
    int room = cols - (size[0] ? slen(size) + 1 : 0), n = slen(name);
    if (n > room) { if (room > 2) { name[room - 2] = '.'; name[room - 1] = '.'; name[room] = 0; } else name[room > 0 ? room : 0] = 0; n = slen(name); }
    int k = 0;
    for (; k < n; k++) out[k] = name[k];
    for (; k < cols - slen(size); k++) out[k] = ' ';
    for (int j = 0; size[j]; j++) out[k++] = size[j];
    out[k] = 0;
}
static void info_text(int i, char *out, int cap) {  // the status line for a selected entry: type, size, permissions
    struct entry *e = &entries[i];
    stat_entry(i);
    out[0] = 0;
    sadd(out, cap, e->link ? "LINK" : e->dir ? "FOLDER" : "FILE");
    if (!e->dir) { sadd(out, cap, " "); uadd(out, cap, e->size); sadd(out, cap, " BYTES"); }
    sadd(out, cap, " ");
    char perm[10];
    for (int b = 0; b < 9; b++) perm[b] = e->mode >> (8 - b) & 1 ? "RWXRWXRWX"[b] : '-';
    perm[9] = 0;
    sadd(out, cap, perm);
}

static void ensure_visible(void) {
    if (sel >= 0 && sel < top) top = sel;
    if (sel >= top + rows) top = sel - rows + 1;
    if (top > count - rows) top = count - rows;
    if (top < 0) top = 0;
}
static void refresh(void) {
    char text[TRTOS_TRTUI_TEXT];
    int n = slen(cwd);
    if (n > cols) { text[0] = '.'; text[1] = '.'; scopy(text + 2, sizeof text - 2, cwd + n - (cols - 2)); }
    else scopy(text, sizeof text, cwd);
    trtos_trtui_set_text(w_path, text);
    for (int i = 0; i < MAX_ROWS; i++) {
        int idx = top + i;
        int shown = i < rows && idx < count;
        trtos_trtui_set_hidden(row[i], !shown);
        if (!shown) continue;
        char line[TRTOS_TRTUI_TEXT];
        row_text(idx, line);
        trtos_trtui_set_text(row[i], line);
        trtos_trtui_set_active(row[i], idx == sel);
    }
    if (msg[0]) scopy(text, sizeof text, msg);
    else if (sel >= 0) info_text(sel, text, sizeof text);
    else {
        text[0] = 0;
        if (!count) sadd(text, sizeof text, "EMPTY FOLDER");
        else { uadd(text, sizeof text, count); sadd(text, sizeof text, truncated ? " ITEMS SHOWN, MORE HIDDEN" : " ITEMS"); }
    }
    if (slen(text) > cols) text[cols] = 0;          // what does not fit the window is cut
    trtos_trtui_set_text(w_status, text);
    trtos_trtui_set_active(b_del, armed);
}

// Rows and columns that fit a w x h window; the unit is the WM's, or smaller when the toolbar would not fit.
static int toolbar_units(void) {                    // toolbar width in units: root and toolbar padding 8, each button text*6+7, gaps 2
    int chars = 0;
    for (int i = 0; i < T_COUNT; i++) chars += slen(tool_label[i]);
    return 6 * chars + 9 * T_COUNT + 6;
}
static void fit(int w, int h) {
    int u = trtos_trtui_wm_unit() > 0 ? trtos_trtui_wm_unit() : 1;
    if (w / toolbar_units() < u) u = w / toolbar_units();
    if (u < 1) u = 1;
    trtos_trtui_set_unit(u);
    rows = 1;
    for (int r = 1; r <= MAX_ROWS; r++) {           // the most rows the toolkit says still fit the height
        for (int i = 0; i < MAX_ROWS; i++) trtos_trtui_set_hidden(row[i], i >= r);
        int pw, ph;
        trtos_trtui_preferred_size(&pw, &ph);
        if (ph > h) break;
        rows = r;
    }
    cols = (w - 11 * u) / (6 * u) - 1;              // text width is (6n-1)u inside 12u of padding in the root and the button
    if (cols > TRTOS_TRTUI_TEXT - 1) cols = TRTOS_TRTUI_TEXT - 1;
    if (cols < 12) cols = 12;
    ensure_visible();
    refresh();
}

// ---- actions ----
static void disarm(void) { armed = 0; }
static void select_name(const char *name) {         // select the entry called name, if there is one
    sel = -1;
    for (int i = 0; i < count; i++) if (!scmp(entries[i].name, name)) { sel = i; break; }
    ensure_visible();
}
static void reload(const char *select) {            // read cwd again, keeping the scroll position; select the named entry
    int r = load_dir(cwd);
    if (r < 0) { say_err("READ", 0, r); count = 0; }
    sel = -1;
    if (select) select_name(select);
    ensure_visible();
}
static void go_to(const char *path, const char *select) {
    int r = load_dir(path);
    if (r < 0) { say_err("OPEN", 0, r); return; }
    top = 0;
    sel = -1;
    if (select) select_name(select);
}
static void go_up(void) {
    char parent[PATH_MAX], name[NAME_MAX];
    int n = slen(cwd);
    if (n <= 1) return;
    scopy(parent, PATH_MAX, cwd);
    while (n > 1 && parent[n - 1] != '/') n--;
    scopy(name, NAME_MAX, parent + n);
    parent[n > 1 ? n - 1 : 1] = 0;                  // cut the last component (keep "/" for the root)
    go_to(parent, name);
}
static void open_sel(void) {
    char path[PATH_MAX];
    if (sel < 0 || !entries[sel].dir) return;
    if (join(path, cwd, entries[sel].name) < 0) { say_err("OPEN", 0, -TRTOS_ENAMETOOLONG); return; }
    go_to(path, 0);
}

static int first_child(const char *dir, char *name) {   // 1 and the name of some entry of the folder, 0 when it is empty, or -errno
    int fd = SYS4(openat, TRTOS_AT_FDCWD, dir, TRTOS_O_RDONLY | TRTOS_O_DIRECTORY, 0);
    if (fd < 0) return fd;
    char buf[1024];
    int found = 0;
    for (int n; !found && (n = SYS(getdents64, fd, buf, sizeof buf)) > 0;)
        for (int off = 0; off < n && !found;) {
            uint16_t reclen;
            __builtin_memcpy(&reclen, buf + off + 16, 2);
            const char *s = buf + off + 19;
            if (scmp(s, ".") && scmp(s, "..") && slen(s) < NAME_MAX) { scopy(name, NAME_MAX, s); found = 1; }
            off += reclen ? reclen : n;
        }
    SYS(close, fd, 0, 0);
    return found;
}
// Deletes a file or link, or a folder with everything in it. Links are removed, never followed.
static int remove_tree(const char *path, int depth) {
    struct stat_buf st;
    int r = do_stat(path, 0, &st);
    if (r < 0) return r;
    if ((st.mode & S_IFMT) != S_IFDIR) return SYS(unlinkat, TRTOS_AT_FDCWD, path, 0);
    if (depth > MAX_DEPTH) return -TRTOS_ENAMETOOLONG;
    for (;;) {                                      // the folder changes as entries go, so ask for one at a time
        char name[NAME_MAX], child[PATH_MAX];
        r = first_child(path, name);
        if (r < 0) return r;
        if (!r) break;
        if ((r = join(child, path, name)) < 0 || (r = remove_tree(child, depth + 1)) < 0) return r;
    }
    return SYS(unlinkat, TRTOS_AT_FDCWD, path, TRTOS_AT_REMOVEDIR);
}
static int copy_file(const char *src, const char *dst, uint32_t mode) {
    int in = SYS4(openat, TRTOS_AT_FDCWD, src, TRTOS_O_RDONLY, 0);
    if (in < 0) return in;
    int out = SYS4(openat, TRTOS_AT_FDCWD, dst, TRTOS_O_WRONLY | TRTOS_O_CREAT | TRTOS_O_EXCL, mode & 0777);
    if (out < 0) { SYS(close, in, 0, 0); return out; }
    int r = 0;
    for (int n; r >= 0 && (n = SYS(read, in, cbuf, sizeof cbuf)) != 0;) {
        if (n < 0) { r = n; break; }
        for (int done = 0; done < n && r >= 0;) {
            int w = SYS(write, out, cbuf + done, n - done);
            if (w <= 0) r = w < 0 ? w : -TRTOS_EIO;
            else done += w;
        }
    }
    SYS(close, in, 0, 0);
    SYS(close, out, 0, 0);
    return r < 0 ? r : 0;
}
// Copies a file, a link or a folder with everything in it to dst, which must not exist.
static int copy_tree(const char *src, const char *dst, int depth) {
    struct stat_buf st;
    int r = do_stat(src, 0, &st);
    if (r < 0) return r;
    uint32_t type = st.mode & S_IFMT;
    if (type == S_IFREG) return copy_file(src, dst, st.mode);
    if (type == S_IFLNK) {
        char target[PATH_MAX];
        int n = SYS4(readlinkat, TRTOS_AT_FDCWD, src, target, PATH_MAX - 1);
        if (n < 0) return n;
        target[n] = 0;
        return SYS(symlinkat, target, TRTOS_AT_FDCWD, dst);
    }
    if (type != S_IFDIR) return -TRTOS_EINVAL;      // devices and the like
    if (depth > MAX_DEPTH) return -TRTOS_ENAMETOOLONG;
    if ((r = SYS(mkdirat, TRTOS_AT_FDCWD, dst, st.mode & 0777)) < 0) return r;
    int fd = SYS4(openat, TRTOS_AT_FDCWD, src, TRTOS_O_RDONLY | TRTOS_O_DIRECTORY, 0);
    if (fd < 0) return fd;
    char buf[1024];
    r = 0;
    for (int n; r >= 0 && (n = SYS(getdents64, fd, buf, sizeof buf)) > 0;)
        for (int off = 0; off < n && r >= 0;) {
            uint16_t reclen;
            __builtin_memcpy(&reclen, buf + off + 16, 2);
            const char *name = buf + off + 19;
            if (scmp(name, ".") && scmp(name, "..")) {
                char from[PATH_MAX], to[PATH_MAX];
                if ((r = join(from, src, name)) >= 0 && (r = join(to, dst, name)) >= 0) r = copy_tree(from, to, depth + 1);
            }
            off += reclen ? reclen : n;
        }
    SYS(close, fd, 0, 0);
    return r < 0 ? r : 0;
}

static void new_folder(void) {
    for (int n = 1; n < 100; n++) {
        char name[NAME_MAX] = "newdir", path[PATH_MAX];
        if (n > 1) uadd(name, NAME_MAX, n);
        int r = join(path, cwd, name);
        if (r >= 0) r = SYS(mkdirat, TRTOS_AT_FDCWD, path, 0755);
        if (r == -TRTOS_EEXIST) continue;
        if (r < 0) { say_err("NEW FOLDER", 0, r); return; }
        reload(name);
        return;
    }
    say("TOO MANY NEW FOLDERS");
}
static void delete_step(void) {                     // first call asks, the second (with the same selection) deletes
    char path[PATH_MAX];
    if (sel < 0) { say("SELECT AN ENTRY FIRST"); return; }
    struct entry *e = &entries[sel];
    if (!armed) {
        armed = 1;
        say(e->dir && !e->link ? "DEL AGAIN: DELETE ALL IN " : "DEL AGAIN TO DELETE ");
        sadd(msg, sizeof msg, e->name);
        return;
    }
    armed = 0;
    msg[0] = 0;
    int r = join(path, cwd, e->name);
    if (r >= 0) r = remove_tree(path, 0);
    if (r < 0) say_err("DELETE", e->name, r);
    else { say("DELETED "); sadd(msg, sizeof msg, e->name); }
    char keep[NAME_MAX];                            // stay at the same place in the list: select the entry that took its place
    int at = sel;
    reload(0);
    if (at < count) { scopy(keep, NAME_MAX, entries[at].name); select_name(keep); }
    else if (count) sel = count - 1;
}
static void remember(int cut) {
    if (sel < 0) { say("SELECT AN ENTRY FIRST"); return; }
    if (join(clip, cwd, entries[sel].name) < 0) { clip[0] = 0; say_err("COPY", 0, -TRTOS_ENAMETOOLONG); return; }
    clip_cut = cut;
    say(cut ? "CUT " : "COPIED ");
    sadd(msg, sizeof msg, entries[sel].name);
}
static void paste(void) {
    char dst[PATH_MAX], name[NAME_MAX];
    if (!clip[0]) { say("NOTHING TO PASTE"); return; }
    scopy(name, NAME_MAX, base_of(clip));
    int r = join(dst, cwd, name);
    if (r < 0) { say_err("PASTE", 0, r); return; }
    char clip_dir[PATH_MAX + 1];                    // into itself: /a pasted into /a or /a/b
    scopy(clip_dir, PATH_MAX, clip);
    sadd(clip_dir, sizeof clip_dir, "/");
    if (starts(dst, clip_dir)) { say("CANNOT PASTE A FOLDER INTO ITSELF"); return; }
    if (clip_cut && !scmp(dst, clip)) { say("ALREADY HERE"); clip[0] = 0; return; }
    for (int n = 0; exists(dst); n++) {             // the name is taken: name-copy, name-copy2, ...
        if (n == 99) { say("NAME TAKEN"); return; }
        char alt[NAME_MAX];
        scopy(alt, NAME_MAX, name);
        sadd(alt, NAME_MAX, "-copy");
        if (n > 0) uadd(alt, NAME_MAX, n + 1);
        if ((r = join(dst, cwd, alt)) < 0) { say_err("PASTE", 0, r); return; }
    }
    if (clip_cut) {
        r = trtos_syscall(TRTOS_SYS_renameat2, TRTOS_AT_FDCWD, (int)clip, TRTOS_AT_FDCWD, (int)dst, 0);
        if (r == -TRTOS_EXDEV) {                    // another mount: copy, then delete the original
            r = copy_tree(clip, dst, 0);
            if (r < 0) remove_tree(dst, 0);         // do not leave half a copy
            else r = remove_tree(clip, 0);
        }
    } else {
        r = copy_tree(clip, dst, 0);
        if (r < 0) remove_tree(dst, 0);
    }
    if (r < 0) { say_err(clip_cut ? "MOVE" : "COPY", base_of(clip), r); return; }
    if (clip_cut) clip[0] = 0;
    reload(base_of(dst));
}

static void page(int dir) {
    top += dir * (rows > 1 ? rows - 1 : 1);
    if (top > count - rows) top = count - rows;
    if (top < 0) top = 0;
}
static void on_tool(trtos_trtui_widget *button, void *user) {
    int tool = *(int *)user;
    if (tool != T_DEL) disarm();
    if (tool != T_DEL) msg[0] = 0;
    switch (tool) {
    case T_UP: go_up(); break;
    case T_NEW: new_folder(); break;
    case T_DEL: delete_step(); break;
    case T_COPY: remember(0); break;
    case T_CUT: remember(1); break;
    case T_PASTE: paste(); break;
    case T_PGUP: page(-1); break;
    case T_PGDN: page(1); break;
    }
    refresh();
}
static void on_row(trtos_trtui_widget *button, void *user) {
    int idx = top + *(int *)user;
    disarm();
    msg[0] = 0;
    if (idx >= count) return;
    if (idx == sel && entries[idx].dir) open_sel();
    else sel = idx;
    refresh();
}
static void move_sel(int to) {
    if (!count) return;
    sel = to < 0 ? 0 : to >= count ? count - 1 : to;
    ensure_visible();
    refresh();
    trtos_trtui_set_focus(row[sel - top]);
}
static int on_event(uint32_t type, uint32_t a, uint32_t b, uint32_t c) {   // the keyboard
    if (type != TRTOS_WM_EV_KEY || !(c & TRTOS_WM_PRESSED)) return 0;
    if (a == 127) { msg[0] = 0; delete_step(); refresh(); return 1; }
    if (a != TRTOS_KEY_UP && a != TRTOS_KEY_DOWN && a != TRTOS_KEY_LEFT && a != TRTOS_KEY_RIGHT && a != 8) return 0;
    disarm();
    msg[0] = 0;
    if (a == TRTOS_KEY_UP) move_sel(sel < 0 ? count - 1 : sel - 1);
    else if (a == TRTOS_KEY_DOWN) move_sel(sel + 1);
    else if (a == TRTOS_KEY_RIGHT) { open_sel(); refresh(); }
    else { go_up(); refresh(); }                    // Left, Backspace
    return 1;
}
static void on_resize(int w, int h) { fit(w, h); }

__attribute__((export_name("trtos_start")))
void trtos_start(void) {
    if (trtos_trtui_open() < 0) SYS(exit, 1, 0, 0);
    trtos_trtui_widget *root = trtos_trtui_root();
    trtos_trtui_set_layout(root, 0, TRTOS_TRTUI_START, 1);      // a column from the top, every part as wide as the window
    trtos_trtui_widget *bar = trtos_trtui_box(root, 1);
    trtos_trtui_set_layout(bar, 1, TRTOS_TRTUI_START, 0);
    for (int i = 0; i < T_COUNT; i++) {
        tool_id[i] = i;
        trtos_trtui_widget *b = trtos_trtui_button(bar, tool_label[i], on_tool, &tool_id[i]);
        if (i == T_DEL) b_del = b;
    }
    w_path = trtos_trtui_label(root, "", 1);
    w_status = trtos_trtui_label(root, "", 1);
    for (int i = 0; i < MAX_ROWS; i++) {
        row_slot[i] = i;
        row[i] = trtos_trtui_button(root, "", on_row, &row_slot[i]);
    }
    trtos_trtui_set_event_hook(on_event);
    trtos_trtui_set_resize_fn(on_resize);
    if (load_dir("/") < 0) count = 0;
    int w, h;
    trtos_trtui_window_size(&w, &h);
    fit(w, h);
    SYS(exit, trtos_trtui_run(), 0, 0);
}
