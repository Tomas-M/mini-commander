#include "includes.h"
#include "types.h"
#include "globals.h"
#include "archive.h"

// Build either a real path or an archive-relative path without truncating it.
static int archive_join(char *path, const char *directory, const char *name)
{
    size_t length=strlen(directory);
    int written=snprintf(path, CMD_MAX, "%s%s%s", directory,
        length && directory[length-1] != '/' ? "/" : "", name);
    if (written >= 0 && written < CMD_MAX) return 0;
    errno=ENAMETOOLONG;
    return -1;
}

// Identify the archive root in a virtual absolute path.
static int archive_path_matches(const PanelProp *panel, const char *path)
{
    size_t root=panel->archive_root;
    return root && !strncmp(panel->path, path, root) && (!path[root] || path[root] == '/');
}

// Resolve a user path inside the archive, including relative parent navigation.
static int archive_relative(char *path, const PanelProp *panel, const char *input)
{
    char joined[CMD_MAX];
    const char *directory=panel->path+panel->archive_root;
    if (input[0] == '/')
    {
        if (!archive_path_matches(panel, input)) { errno=EXDEV; return -1; }
        directory="";
        input+=panel->archive_root;
    }
    if (archive_join(joined, directory+(*directory == '/'), input) < 0) return -1;

    size_t length=0;
    char *next, *part=strtok_r(joined, "/", &next);
    for (; part; part=strtok_r(NULL, "/", &next))
    {
        if (!strcmp(part, ".")) continue;
        if (!strcmp(part, ".."))
        {
            if (!length) { errno=EPERM; return -1; }
            while (length && path[length-1] != '/') length--;
            if (length) length--;
            continue;
        }
        if (length) path[length++]='/';
        size_t size=strlen(part);
        memcpy(path+length, part, size);
        length+=size;
    }
    path[length]=0;
    return 0;
}

// Resolve explicit entries and the parent directories implied by descendants.
static mode_t archive_item_mode(const Archive *archive, const char *path)
{
    if (!*path) return S_IFDIR;
    const ArchiveEntry *entry=archive_section(archive, path);
    if (entry) return entry->mode;
    for (size_t i=0; i < archive->count; i++)
        if (archive_contains(path, archive->entries[i].path)) return S_IFDIR;
    return 0;
}

// Reject a destination below an archived file or symlink before packing it.
static int archive_parents(const Archive *archive, char *path)
{
    for (char *slash=strchr(path, '/'); slash; slash=strchr(slash+1, '/'))
    {
        *slash=0;
        const ArchiveEntry *entry=archive_section(archive, path);
        *slash='/';
        if (entry && !S_ISDIR(entry->mode)) { errno=ENOTDIR; return -1; }
    }
    return 0;
}

// Extract selected regular entries to a private tree. Archive links are never followed.
static int archive_materialize(const Archive *archive, const char *member, const char *path, mode_t mode)
{
    if (S_ISDIR(mode) && mkdir(path, 0755) < 0) return -1;
    size_t prefix=strlen(member);
    for (size_t i=0; i < archive->count; i++)
    {
        const ArchiveEntry *entry=&archive->entries[i];
        if (!archive_contains(member, entry->path)) continue;
        const char *suffix=entry->path+prefix;
        if (!*suffix && S_ISDIR(entry->mode)) continue;
        char output[CMD_MAX];
        if (*suffix)
        {
            if (archive_join(output, path, suffix+1) < 0) return -1;
        }
        else strcpy(output, path);
        if (!S_ISREG(entry->mode) && !S_ISDIR(entry->mode)) { errno=ENOTSUP; return -1; }
        char *slash=S_ISDIR(entry->mode) ? NULL : strrchr(output, '/');
        if (slash) *slash=0;
        int error=mkdir_recursive(output, 0755);
        if (error) { errno=error; return -1; }
        if (!slash) continue;
        *slash='/';
        int fd=open(output, O_WRONLY|O_CREAT|O_EXCL, (entry->mode&0777)|S_IRUSR);
        if (fd < 0) return -1;
        int result=archive_extract(archive, entry, fd);
        error=result < 0 ? errno : 0;
        if (entry->mtime) futimens(fd, (struct timespec[]) {{0, UTIME_OMIT}, {entry->mtime, 0}});
        if (close(fd) < 0 && !error) error=errno;
        if (error) { errno=error; return -1; }
    }
    return 0;
}

// An existing archive is an input to its own transfer and cannot be overwritten by it.
static int archive_on_path(const Archive *archive, const char *path)
{
    char *resolved=realpath(path, NULL);
    int contains=archive_contains(resolved ? resolved : path, archive->path);
    free(resolved);
    struct stat info;
    return contains || (stat(path, &info) == 0 && info.st_dev == archive->info.st_dev && info.st_ino == archive->info.st_ino);
}

// Packers may silently omit links or special files. A skipped child blocks the entire add.
static int archive_copy_for_pack(const char *source, const char *target, operationContext *context)
{
    struct stat info;
    if (lstat(source, &info) == 0)
    {
        if (S_ISREG(info.st_mode)) return copy_operation(source, target, context);
        if (S_ISDIR(info.st_mode))
        {
            // Keep the staging directory writable until its children are copied.
            if (mkdir(target, 0700) == 0) return OPERATION_RETRY_AFTER_CHILDS;
            if (errno == EEXIST && chmod(target, (info.st_mode&0777)|0500) == 0) return OPERATION_OK;
        }
        else errno=ENOTSUP;
    }
    show_errormsg(SPRINTF("Cannot add '%s':\n%s", source, strerror(errno)));
    return OPERATION_SKIP;
}

// Resolve a single selection, stage its data as needed, and commit before removing its source.
static int archive_transfer_item(const PanelProp *panel, const PanelProp *target_panel,
    const char *target, const char *name, int count, int moving, operationContext *context)
{
    Archive source={0}, destination={0};
    Archive *from=panel->archive_root ? &source : NULL;
    Archive *to=target_panel ? &destination : NULL;
    char source_path[CMD_MAX], destination_path[CMD_MAX], member[CMD_MAX], destination_member[CMD_MAX];
    char stage[CMD_MAX];
    int staged=0, result=-1;
    struct stat source_info;
    mode_t mode;

    if (from)
    {
        if (archive_load(from, SPRINTF("%.*s", (int)panel->archive_root, panel->path)) < 0 ||
            archive_relative(member, panel, name) < 0) goto done;
        mode=archive_item_mode(from, member);
        if (!mode) { errno=ENOENT; goto done; }
        if (!S_ISDIR(mode) && !S_ISREG(mode)) { errno=ENOTSUP; goto done; }
        if (moving && !archive_writable(from)) { errno=ENOTSUP; goto done; }
    }
    else
    {
        if (archive_join(source_path, panel->path, name) < 0 || lstat(source_path, &source_info) < 0) goto done;
        mode=source_info.st_mode;
    }

    if (to)
    {
        const char *root=SPRINTF("%.*s", (int)target_panel->archive_root, target_panel->path);
        if (from && !strcmp(from->path, root)) to=from;
        else if (archive_load(to, root) < 0) goto done;
        else if (from && !strcmp(from->path, to->path)) to=from;
        if (!archive_writable(to)) { errno=ENOTSUP; goto done; }
        char directory[CMD_MAX];
        if (archive_relative(directory, target_panel, target) < 0) goto done;
        if (S_ISDIR(archive_item_mode(to, directory)))
        {
            if (archive_join(destination_member, directory, name) < 0) goto done;
        }
        else
        {
            if (count > 1) { errno=ENOTDIR; goto done; }
            strcpy(destination_member, directory);
        }
        if (archive_parents(to, destination_member) < 0) goto done;
        if (from == to && (archive_contains(member, destination_member) || archive_contains(destination_member, member)))
        { errno=EINVAL; goto done; }
        if (!from && archive_on_path(to, source_path)) { errno=EINVAL; goto done; }

        mode_t existing=archive_item_mode(to, destination_member);
        if (existing)
        {
            if (!S_ISREG(existing) || !S_ISREG(mode)) { errno=ENOTSUP; goto done; }
            result=confirm_file_overwrite(SPRINTF("%s/%s", to->path, destination_member), context);
            if (result != OPERATION_OK) goto done;
            result=-1;
        }
    }

    if (archive_stage(stage) < 0) goto done;
    staged=1;
    if (to)
    {
        if (archive_join(destination_path, stage, destination_member) < 0) goto done;
        char *slash=strrchr(destination_path, '/');
        *slash=0;
        int error=mkdir_recursive(destination_path, 0755);
        *slash='/';
        if (error) { errno=error; goto done; }
        result=from ? archive_materialize(from, member, destination_path, mode) :
            run_path_operation(archive_copy_for_pack, source_path, destination_path, 0);
        if (result != OPERATION_OK) goto done;
        result=archive_change(to, stage, destination_member, moving && from == to ? member : NULL);
    }
    else
    {
        if (panel_transfer_path(stage, name, target, count, source_path, destination_path) < 0) goto done;
        if (archive_on_path(from, destination_path)) { errno=EINVAL; goto done; }
        if (archive_materialize(from, member, source_path, mode) < 0) goto done;
        result=run_path_operation(copy_operation, source_path, destination_path, moving);
    }

    if (moving && result == OPERATION_OK && (!from || from != to))
    {
        if (from) result=archive_change(from, NULL, NULL, member);
        else
        {
            struct stat current;
            result=lstat(source_path, &current);
            if (!result)
            {
                int same_inode=source_info.st_dev == current.st_dev && source_info.st_ino == current.st_ino;
                int same_change=source_info.st_ctim.tv_sec == current.st_ctim.tv_sec &&
                    source_info.st_ctim.tv_nsec == current.st_ctim.tv_nsec;
                if (!same_inode || !same_change) { errno=ESTALE; result=-1; }
                else result=run_path_operation(delete_operation, source_path, "", 0);
            }
        }
        if (result < 0)
        {
            show_errormsg(SPRINTF("Copied '%s'. Cannot remove source:\n%s", name, strerror(errno)));
            result=OPERATION_SKIP;
        }
    }

done:
    {
        int error=errno;
        if (staged) archive_discard(stage);
        archive_free(&source);
        archive_free(&destination);
        errno=error;
        return result;
    }
}

// Handle transfers with an archive endpoint and keep failed items marked.
int archive_transfer(PanelProp *source, PanelProp *other, const char *target, int moving)
{
    PanelProp *destination=NULL;
    if (target[0] != '/' && source->archive_root) destination=source;
    else if (archive_path_matches(source, target)) destination=source;
    else if (archive_path_matches(other, target)) destination=other;
    if (!source->archive_root && !destination) return 0;
    if (!*target) { show_errormsg("Enter a destination path"); return 1; }

    int selected=source->num_selected_files;
    operationContext context={0};
    for (FileNode *file=source->files; file; file=file->next)
    {
        if (!strcmp(file->name, "..") || !(selected ? file->is_selected : !strcmp(file->name, source->file_under_cursor))) continue;
        int result=archive_transfer_item(source, destination, target, file->name, selected, moving, &context);
        if (result < 0)
        {
            int error=errno;
            show_errormsg(SPRINTF("Cannot %s '%s':\n%s", moving ? "move" : "copy", file->name, strerror(error)));
            if (error == ENOTSUP) break;
        }
        if (result == OPERATION_ABORT) break;
        if (!result && selected) select_file(source, file, 0);
    }
    return 1;
}

// Add a real empty directory from a private tree, allowing missing parents.
int archive_mkdir(PanelProp *panel, const char *target)
{
    Archive archive={0};
    char member[CMD_MAX], stage[CMD_MAX], path[CMD_MAX];
    if (archive_relative(member, panel, target) < 0 ||
        archive_load(&archive, SPRINTF("%.*s", (int)panel->archive_root, panel->path)) < 0) return errno;

    int error=0;
    mode_t mode=archive_item_mode(&archive, member);
    if (mode) error=S_ISDIR(mode) ? 0 : EEXIST;
    else if (!archive_writable(&archive)) error=ENOTSUP;
    else if (archive_parents(&archive, member) < 0 || archive_stage(stage) < 0) error=errno;
    else
    {
        error=archive_join(path, stage, member) < 0 ? errno : mkdir_recursive(path, 0755);
        if (!error && archive_change(&archive, stage, member, NULL) < 0) error=errno;
        archive_discard(stage);
    }
    archive_free(&archive);
    return error;
}

// Delete marked archive entries, including descendants of selected directories.
void archive_delete(PanelProp *panel)
{
    int selected=panel->num_selected_files;
    for (FileNode *file=panel->files; file; file=file->next)
    {
        if (!strcmp(file->name, "..") || !(selected ? file->is_selected : !strcmp(file->name, panel->file_under_cursor))) continue;
        Archive archive={0};
        char member[CMD_MAX];
        int result=archive_load(&archive, SPRINTF("%.*s", (int)panel->archive_root, panel->path));
        if (!result && !archive_writable(&archive)) { errno=ENOTSUP; result=-1; }
        if (!result) result=archive_relative(member, panel, file->name);
        if (!result) result=archive_change(&archive, NULL, NULL, member);
        int error=errno;
        archive_free(&archive);
        if (result < 0)
        {
            show_errormsg(SPRINTF("Cannot delete '%s':\n%s", file->name, strerror(error)));
            if (error == ENOTSUP) break;
        }
        else if (selected) select_file(panel, file, 0);
    }
}
