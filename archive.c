#include "includes.h"
#include "types.h"
#include "globals.h"
#include "archive.h"

// A match must end at a path component boundary.
int archive_contains(const char *parent, const char *path)
{
    size_t length=strlen(parent);
    return !length || (!strncmp(parent, path, length) && (!path[length] || path[length] == '/'));
}

// Listings are sorted by canonical member path.
const ArchiveEntry *archive_section(const Archive *archive, const char *path)
{
    size_t start=0, end=archive->count;
    while (start < end)
    {
        size_t middle=start+(end-start)/2;
        int order=strcmp(path, archive->entries[middle].path);
        if (!order) return &archive->entries[middle];
        if (order < 0) end=middle;
        else start=middle+1;
    }
    return NULL;
}

// Stage files in a directory accessible only to this user.
int archive_stage(char *directory)
{
    const char *base=getenv("TMPDIR");
    if (!base || *base != '/') base="/tmp";
    if (snprintf(directory, CMD_MAX, "%s/mc-XXXXXX", base) >= CMD_MAX)
    { errno=ENAMETOOLONG; return -1; }
    return mkdtemp(directory) ? 0 : -1;
}

// Reuse one path buffer throughout the walk, and never follow staged links.
static void discard_tree(char *path, size_t length)
{
    struct stat info;
    if (lstat(path, &info) != 0) return;
    if (!S_ISDIR(info.st_mode)) { unlink(path); return; }
    chmod(path, 0700);
    DIR *dir=opendir(path);
    if (!dir) return;
    struct dirent *entry;
    while ((entry=readdir(dir)))
    {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        int tail=snprintf(path+length, CMD_MAX-length, "/%s", entry->d_name);
        if ((size_t)tail < CMD_MAX-length) discard_tree(path, length+tail);
    }
    closedir(dir);
    path[length]=0;
    rmdir(path);
}

// Discard the private stage even after a partial extraction or copy.
void archive_discard(const char *directory)
{
    char path[CMD_MAX];
    size_t length=strlen(directory);
    memcpy(path, directory, length+1);
    discard_tree(path, length);
}

// Append a row for an explicit member or an implied ancestor directory.
static FileNode *archive_row(const char *name, size_t length, const ArchiveEntry *entry)
{
    FileNode *file=calloc(1, sizeof(*file));
    if (!file) return NULL;
    file->name=strndup(name, length);
    if (!file->name) { free(file); return NULL; }
    file->chmod=entry ? entry->mode : S_IFDIR|0755;
    file->mtime=entry ? entry->mtime : 0;
    file->size=entry && entry->size > 0 ? entry->size : 0;
    file->is_dir=S_ISDIR(file->chmod);
    file->is_link=S_ISLNK(file->chmod);
    return file;
}

// Project the full member listing onto one virtual directory.
int archive_list(PanelProp *panel)
{
    char path[CMD_MAX];
    memcpy(path, panel->path, panel->archive_root);
    path[panel->archive_root]=0;
    Archive archive;
    if (archive_load(&archive, path) != 0) return -1;
    const char *prefix=panel->path+panel->archive_root;
    if (*prefix) prefix++;
    size_t length=strlen(prefix), panel_length=strlen(panel->path);
    const ArchiveEntry *directory=archive_section(&archive, prefix);
    int exists=!length || (directory && S_ISDIR(directory->mode));
    if (directory && !exists) { archive_free(&archive); errno=ENOTDIR; return -1; }

    FileNode *head=archive_row("..", 2, NULL), *last=head;
    int count=1, error=head ? 0 : errno;
    for (size_t i=0; !error && i < archive.count; i++)
    {
        const ArchiveEntry *entry=&archive.entries[i];
        if (!archive_contains(prefix, entry->path) || !entry->path[length]) continue;
        const char *name=entry->path+length+(length != 0);
        const char *slash=strchr(name, '/');
        size_t width=slash ? (size_t)(slash-name) : strlen(name);
        exists=1;
        if (slash)
        {
            // Descendants are contiguous, even when their directory has no record.
            if (strlen(last->name) == width && !memcmp(last->name, name, width)) continue;
            size_t end=slash-entry->path;
            if (end >= sizeof(path)) continue;
            memcpy(path, entry->path, end);
            path[end]=0;
            if (archive_section(&archive, path)) continue;
        }
        if (panel_length+1+width >= sizeof(panel->path)) continue;
        last->next=archive_row(name, width, slash ? NULL : entry);
        if (!last->next) { error=errno; break; }
        last=last->next;
        count++;
    }
    archive_free(&archive);
    if (error || !exists)
    {
        free_file_nodes(head);
        errno=error ? error : ENOENT;
        return -1;
    }
    int had_selection=panel->num_selected_files;
    panel->num_selected_files=0;
    panel->bytes_selected_files=0;
    for (FileNode *file=head; had_selection && file; file=file->next)
        for (FileNode *old=panel->files; old; old=old->next)
            if (old->is_selected && !strcmp(file->name, old->name))
            { select_file(panel, file, 1); break; }
    free_file_nodes(panel->files);
    panel->files=head;
    panel->files_count=count;
    return count;
}

// Interpret dot components inside the current archive, including leaving its root.
int archive_directory(PanelProp *panel, char *path)
{
    size_t root=panel->archive_root;
    if (!root || strncmp(path, panel->path, root) || (path[root] && path[root] != '/')) return 0;
    char *out=path+root;
    for (char *part=out; *part;)
    {
        while (*part == '/') part++;
        char *end=part+strcspn(part, "/");
        size_t width=end-part;
        if (width == 2 && !memcmp(part, "..", 2))
        {
            if (out == path+root)
            {
                memmove(memrchr(path, '/', root), end, strlen(end)+1);
                if (!*path) strcpy(path, "/");
                return 0;
            }
            while (*--out != '/') {}
        }
        else if (width && !(width == 1 && *part == '.'))
        {
            *out++='/';
            memmove(out, part, width);
            out+=width;
        }
        part=end;
    }
    *out=0;
    return set_panel_directory(panel, path, root) == 0 ? 1 : -1;
}

// Opening an archive is an Enter action; panel state survives a tool failure.
int archive_open(PanelProp *panel, const FileNode *file)
{
    if (panel->archive_root || !archive_format(file->name)) return 0;
    char path[CMD_MAX];
    int length=snprintf(path, sizeof(path), "%s%s%s", panel->path,
        strcmp(panel->path, "/") ? "/" : "", file->name);
    if ((size_t)length >= sizeof(path)) show_errormsg("Archive path is too long");
    else if (set_panel_directory(panel, path, length) != 0)
        show_errormsg(SPRINTF("Cannot open archive:\n%s\n%s", path,
            errno == ENOENT ? "Archive or external tool unavailable" : strerror(errno)));
    return 1;
}

typedef struct {
    Archive *archive;
    const char *path, *directory, *member;
    mode_t mode;
} ArchiveEdit;

typedef struct {
    WINDOW *saved, *window;
    int cursor;
} ArchiveWait;

// Show a status message while the external tools save an archive.
static ArchiveWait archive_wait_message(void)
{
    int height=getmaxy(stdscr), width=getmaxx(stdscr);
    if (width > 38) width=38;
    ArchiveWait wait={0};
    if (height >= 5 && width >= 16 && (wait.saved=dupwin(newscr)))
    {
        wait.window=newwin(5, width, (height-5)/2, (getmaxx(stdscr)-width)/2);
        if (wait.window)
        {
            wait.cursor=curs_set(0);
            wbkgd(wait.window, COLOR_PAIR(COLOR_BLACK_ON_WHITE));
            draw_dialog_frame(wait.window, 3);
            draw_dialog_text(wait.window, 2, "Saving archive. Please wait...");
            wrefresh(wait.window);
        }
    }
    return wait;
}

// Restore the panel or editor without losing the packer's errno.
static void archive_wait_done(ArchiveWait wait)
{
    int error=errno;
    if (wait.window)
    {
        delwin(wait.window);
        overwrite(wait.saved, newscr);
        wrefresh(newscr);
        if (wait.cursor != ERR) curs_set(wait.cursor);
    }
    if (wait.saved) delwin(wait.saved);
    errno=error;
}

// Apply a panel operation with the status message visible throughout the write.
int archive_change(Archive *archive, const char *directory, const char *const *add, const char *const *remove)
{
    ArchiveWait wait=archive_wait_message();
    int result=archive_update(archive, directory, add, remove, NULL);
    archive_wait_done(wait);
    return result;
}

// Commit on each editor save, then reload to track the newly replaced archive.
static int save_archive_member(void *data, const char *filename)
{
    ArchiveEdit *edit=data;
    if (chmod(filename, edit->mode & 0777) != 0) return -1;
    ArchiveWait wait=archive_wait_message();
    int result=archive_update(edit->archive, edit->directory, (const char *[]){edit->member,NULL}, NULL, edit->path);
    int error=errno;
    chmod(filename, 0600);
    errno=error;
    archive_wait_done(wait);
    return result;
}

// The packer streams one regular file into a private stage for the existing editor.
void archive_view(const PanelProp *panel, const FileNode *file, int editing)
{
    char archive_path[CMD_MAX], label[CMD_MAX];
    memcpy(archive_path, panel->path, panel->archive_root);
    archive_path[panel->archive_root]=0;
    if ((size_t)snprintf(label, sizeof(label), "%s/%s", panel->path, file->name) >= sizeof(label))
    { show_errormsg("Archive member path is too long"); return; }
    const char *member=label+panel->archive_root+1;
    Archive archive;
    int error=0;
    if (archive_load(&archive, archive_path) != 0) error=errno;
    else
    {
        const ArchiveEntry *entry=archive_section(&archive, member);
        char directory[CMD_MAX], filename[CMD_MAX];
        if (!entry) error=ENOENT;
        else if (!S_ISREG(entry->mode) || (editing && !archive_writable(&archive))) error=ENOTSUP;
        else if (archive_stage(directory) != 0) error=errno;
        else
        {
            if ((size_t)snprintf(filename, sizeof(filename), "%s/%s", directory, member) >= sizeof(filename))
                error=ENAMETOOLONG;
            else
            {
                char *slash=strrchr(filename, '/');
                *slash=0;
                error=mkdir_recursive(filename, 0700);
                *slash='/';
                int fd=error ? -1 : open(filename, O_WRONLY|O_CREAT|O_EXCL, 0600);
                if (!error && fd < 0) error=errno;
                if (fd >= 0)
                {
                    if (archive_extract(&archive, entry, fd) != 0) error=errno;
                    if (close(fd) != 0 && !error) error=errno;
                }
                ArchiveEdit edit={&archive, archive_path, directory, member, entry->mode};
                EditorTarget target={label, editing ? save_archive_member : NULL, &edit};
                if (!error) view_edit_file(filename, editing, &target);
            }
            archive_discard(directory);
        }
        archive_free(&archive);
    }
    if (error) show_errormsg(SPRINTF("Cannot open archive member:\n%s\n%s", label, strerror(error)));
}
