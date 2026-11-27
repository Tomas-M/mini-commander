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

// Plan regular files and empty directories before streaming into the private stage.
static int archive_materialize(const Archive *archive, const char *stage, const char *const *members)
{
    ArchiveOutput *outputs=calloc(archive->count, sizeof(*outputs));
    if (!outputs) return -1;
    size_t count=0;
    int error=0;
    for (size_t i=0; i < archive->count; i++)
    {
        const ArchiveEntry *entry=&archive->entries[i];
        size_t member=0;
        while (members[member] && !archive_contains(members[member], entry->path)) member++;
        if (!members[member]) continue;
        if (!S_ISREG(entry->mode) && !S_ISDIR(entry->mode)) { error=ENOTSUP; break; }
        char output[CMD_MAX];
        if (archive_join(output, stage, entry->path) != 0) { error=errno; break; }
        char *slash=S_ISDIR(entry->mode) ? NULL : strrchr(output, '/');
        if (slash) *slash=0;
        error=mkdir_recursive(output, 0755);
        if (error) break;
        if (!slash) continue;
        *slash='/';
        char *path=strdup(output);
        if (!path) { error=errno; break; }
        outputs[count++]=(ArchiveOutput){entry,path};
    }
    if (!error && archive_extract_batch(archive, outputs, count) != 0) error=errno;
    for (size_t i=0; i<count; i++) free(outputs[i].path);
    free(outputs);
    if (error) { errno=error; return -1; }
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

typedef struct {
    char *path;
    struct stat info;
    int entered;
} ArchiveSource;

typedef struct {
    FileNode *file;
    char *source, *target;
    ArchiveSource *members;
    size_t member_count, member_capacity;
    int copied;
} ArchiveTransfer;

// Track each member copied during F6 so later changes do not get deleted.
static int record_archive_source(ArchiveTransfer *item, const char *path, const struct stat *info)
{
    if (!item) return 0;
    if (item->member_count == item->member_capacity)
    {
        if (item->member_capacity > SIZE_MAX/2/sizeof(*item->members)) { errno=ENOMEM; return -1; }
        size_t capacity=item->member_capacity ? item->member_capacity*2 : 16;
        ArchiveSource *members=realloc(item->members, capacity*sizeof(*members));
        if (!members) return -1;
        item->members=members;
        item->member_capacity=capacity;
    }
    char *name=strdup(path);
    if (!name) return -1;
    item->members[item->member_count++]=(ArchiveSource){.path=name,.info=*info};
    return 0;
}

// Packers may silently omit links or special files. A skipped child blocks the entire add.
static int archive_copy_for_pack(const char *source, const char *target, operationContext *context)
{
    struct stat info;
    if (lstat(source, &info) == 0)
    {
        if (S_ISREG(info.st_mode))
        {
            if (record_archive_source(context->data, source, &info) == 0)
                return copy_operation(source, target, context);
        }
        else if (S_ISDIR(info.st_mode))
        {
            // Keep the staging directory writable until its children are copied.
            if (mkdir(target, 0700) == 0)
            {
                if (record_archive_source(context->data, source, &info) == 0)
                    return OPERATION_RETRY_AFTER_CHILDS;
            }
            else if (errno == EEXIST && chmod(target, (info.st_mode&0777)|0500) == 0) return OPERATION_OK;
        }
        else errno=ENOTSUP;
    }
    show_errormsg(SPRINTF("Cannot add '%s':\n%s", source, strerror(errno)));
    return OPERATION_SKIP;
}

// Read the actual archive behind a virtual panel path.
static int load_panel_archive(Archive *archive, const PanelProp *panel)
{
    return archive_load(archive, SPRINTF("%.*s", (int)panel->archive_root, panel->path));
}

// Index the recorded paths without depending on the filesystem's traversal order.
static int compare_archive_sources(const void *a, const void *b)
{
    return strcmp(((const ArchiveSource *)a)->path, ((const ArchiveSource *)b)->path);
}

// Once deletion descends into a directory its own ctime changes as children are removed.
static int archive_source_matches(const ArchiveSource *member, const struct stat *current)
{
    const struct stat *saved=&member->info;
    int same_inode=saved->st_dev == current->st_dev && saved->st_ino == current->st_ino;
    int same_change=saved->st_ctim.tv_sec == current->st_ctim.tv_sec && saved->st_ctim.tv_nsec == current->st_ctim.tv_nsec;
    return same_inode && (same_change || (member->entered && S_ISDIR(current->st_mode)));
}

// Recheck each path at deletion time; entries added after staging must stay on disk.
static int can_delete_archive_source(const char *path, const struct stat *current, void *data)
{
    ArchiveTransfer *item=data;
    ArchiveSource key={.path=(char *)path};
    ArchiveSource *member=bsearch(&key, item->members, item->member_count, sizeof(*member), compare_archive_sources);
    if (!member || !archive_source_matches(member, current)) return 0;
    if (S_ISDIR(current->st_mode)) member->entered=1;
    return 1;
}

// Validate the whole selected tree before deleting any part of it.
static int remove_copied_file(ArchiveTransfer *item)
{
    for (size_t i=0; i<item->member_count; i++)
    {
        ArchiveSource *member=&item->members[i];
        struct stat current;
        if (lstat(member->path, &current) != 0) return -1;
        if (!archive_source_matches(member, &current)) { errno=ESTALE; return -1; }
    }
    qsort(item->members, item->member_count, sizeof(*item->members), compare_archive_sources);
    operationContext context={.confirm_all_yes=1,.data=item,.can_delete=can_delete_archive_source};
    return run_path_operation(delete_operation, item->source, "", &context);
}

// Resolve a member or filesystem path before staging any changes.
static int plan_transfer(const PanelProp *panel, ArchiveTransfer *item, const Archive *from, const Archive *to,
    const char *target, int target_dir, int count, operationContext *context)
{
    const char *name=item->file->name;
    char source[CMD_MAX], destination[CMD_MAX], unused[CMD_MAX];
    mode_t mode;
    if (from)
    {
        if (archive_relative(source, panel, name) != 0) return -1;
        mode=archive_item_mode(from, source);
        if (!mode) { errno=ENOENT; return -1; }
    }
    else
    {
        struct stat info;
        if (archive_join(source, panel->path, name) != 0 || lstat(source, &info) != 0) return -1;
        mode=info.st_mode;
    }
    if (!S_ISREG(mode) && !S_ISDIR(mode)) { errno=ENOTSUP; return -1; }

    if (!to)
    {
        if (panel_transfer_path("", name, target, count, unused, destination) != 0) return -1;
        if (archive_on_path(from, destination)) { errno=EINVAL; return -1; }
    }
    else
    {
        if (target_dir)
        {
            if (archive_join(destination, target, name) != 0) return -1;
        }
        else strcpy(destination, target);
        if (archive_parents(to, destination) != 0) return -1;
        if (from == to && (archive_contains(source, destination) || archive_contains(destination, source)))
        { errno=EINVAL; return -1; }
        if (!from && archive_on_path(to, source)) { errno=EINVAL; return -1; }
        mode_t existing=archive_item_mode(to, destination);
        if (existing)
        {
            if (!S_ISREG(existing) || !S_ISREG(mode)) { errno=ENOTSUP; return -1; }
            int choice=confirm_file_overwrite(SPRINTF("%s/%s", to->path, destination), context);
            if (choice != OPERATION_OK) return choice;
        }
    }
    item->source=strdup(source);
    item->target=strdup(destination);
    return item->source && item->target ? OPERATION_OK : -1;
}

// Route the prepared item to disk or move it into the private archive staging tree.
static int stage_transfer(ArchiveTransfer *item, const Archive *from, const char *source_stage,
    const char *target_stage, int moving)
{
    char source[CMD_MAX], target[CMD_MAX];
    if (archive_join(source, source_stage, item->source) != 0 ||
        archive_join(target, target_stage, item->target) != 0) return -1;
    if (!*target_stage)
    {
        operationContext context={.moving=moving,.protected_path=from->path,.protected_file=&from->info};
        return run_path_operation(copy_operation, source, target, &context);
    }
    if (!from)
    {
        int inside=target_inside_source(source, target);
        if (inside < 0) return -1;
        if (inside)
        {
            show_errormsg(SPRINTF("Cannot stage a source inside itself:\n%s", source));
            return OPERATION_SKIP;
        }
    }

    char *slash=strrchr(target, '/');
    *slash=0;
    int error=mkdir_recursive(target, 0755);
    *slash='/';
    if (error) { errno=error; return -1; }
    if (from) return rename(source, target);
    operationContext context={.data=moving ? item : NULL};
    return run_path_operation(archive_copy_for_pack, source, target, &context);
}

// Load each archive once and commit one set of additions or removals per archive.
int archive_transfer(PanelProp *source, PanelProp *other, const char *target, int moving)
{
    PanelProp *destination=NULL;
    if (target[0] != '/' && source->archive_root) destination=source;
    else if (archive_path_matches(source, target)) destination=source;
    else if (archive_path_matches(other, target)) destination=other;
    if (!source->archive_root && !destination) return 0;
    if (!*target) { show_errormsg("Enter a destination path"); return 1; }

    Archive source_archive={0}, target_archive={0};
    Archive *from=source->archive_root ? &source_archive : NULL;
    Archive *to=destination ? &target_archive : NULL;
    char source_stage[CMD_MAX]="", target_stage[CMD_MAX]="", member_dir[CMD_MAX];
    int selected=source->num_selected_files, count=selected ? selected : 1;
    ArchiveTransfer *items=calloc(count, sizeof(*items));
    const char **adds=calloc(count+1, sizeof(*adds)), **removes=calloc(count+1, sizeof(*removes));
    int planned=0, copied=0, error=0, target_dir=0;
    operationContext context={0};

    if (!items || !adds || !removes) { error=ENOMEM; goto done; }
    if (from && load_panel_archive(from, source) != 0) { error=errno; goto done; }
    if (to)
    {
        const char *root=SPRINTF("%.*s", (int)destination->archive_root, destination->path);
        if (from && !strcmp(from->path, root)) to=from;
        else if (load_panel_archive(to, destination) != 0) { error=errno; goto done; }
        else if (from && !strcmp(from->path, to->path)) to=from;
        if (archive_relative(member_dir, destination, target) != 0) { error=errno; goto done; }
        target=member_dir;
        target_dir=S_ISDIR(archive_item_mode(to, target));
        if (count > 1 && !target_dir) { error=ENOTDIR; goto done; }
    }
    if ((to && !archive_writable(to)) || (from && moving && !archive_writable(from)))
    { error=ENOTSUP; goto done; }

    for (FileNode *file=source->files; file; file=file->next)
    {
        if (!strcmp(file->name, "..") || !(selected ? file->is_selected : !strcmp(file->name, source->file_under_cursor))) continue;
        ArchiveTransfer *item=&items[planned];
        item->file=file;
        int result=plan_transfer(source, item, from, to, target, target_dir, count, &context);
        if (result == OPERATION_ABORT) goto done;
        if (result == OPERATION_OK) { removes[planned++]=item->source; continue; }
        if (result < 0) show_errormsg(SPRINTF("Cannot %s '%s':\n%s", moving ? "move" : "copy", file->name, strerror(errno)));
        free(item->source);
        free(item->target);
        *item=(ArchiveTransfer){0};
    }
    if (!planned) goto done;

    if (from)
    {
        if (archive_stage(source_stage) != 0) { source_stage[0]=0; error=errno; goto done; }
        if (archive_materialize(from, source_stage, removes) != 0) { error=errno; goto done; }
    }
    if (to && archive_stage(target_stage) != 0) { target_stage[0]=0; error=errno; goto done; }

    for (int i=0; i<planned; i++)
    {
        ArchiveTransfer *item=&items[i];
        int result=stage_transfer(item, from, source_stage, target_stage, moving);
        if (result < 0) show_errormsg(SPRINTF("Cannot copy '%s':\n%s", item->file->name, strerror(errno)));
        if (result == OPERATION_ABORT && to) goto done;
        if (result == OPERATION_ABORT) break;
        if (result != OPERATION_OK) continue;
        item->copied=1;
        adds[copied]=item->target;
        removes[copied++]=item->source;
    }
    if (!copied) goto done;
    removes[copied]=NULL;

    if (to && archive_change(to, target_stage, adds, moving && to == from ? removes : NULL) != 0)
    { error=errno; goto done; }
    if (moving && from && from != to && archive_change(from, NULL, NULL, removes) != 0)
    {
        show_errormsg(SPRINTF("Copied files. Cannot remove archive sources:\n%s", strerror(errno)));
        goto done;
    }
    for (int i=0; i<planned; i++)
    {
        ArchiveTransfer *item=&items[i];
        if (!item->copied) continue;
        if (moving && !from)
        {
            int result=remove_copied_file(item);
            if (result < 0)
                show_errormsg(SPRINTF("Copied '%s'. Cannot remove source:\n%s", item->source, strerror(errno)));
            if (result == OPERATION_ABORT) break;
            if (result != OPERATION_OK) continue;
        }
        if (selected) select_file(source, item->file, 0);
    }

done:
    if (error) show_errormsg(SPRINTF("Cannot %s archive items:\n%s", moving ? "move" : "copy", strerror(error)));
    if (*target_stage) archive_discard(target_stage);
    if (*source_stage) archive_discard(source_stage);
    for (int i=0; i<planned; i++)
    {
        ArchiveTransfer *item=&items[i];
        for (size_t j=0; j<item->member_count; j++) free(item->members[j].path);
        free(item->members);
        free(item->source);
        free(item->target);
    }
    free(items);
    free(adds);
    free(removes);
    archive_free(&source_archive);
    archive_free(&target_archive);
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
        if (!error && archive_change(&archive, stage, (const char *[]){member,NULL}, NULL) < 0) error=errno;
        archive_discard(stage);
    }
    archive_free(&archive);
    return error;
}

// Delete marked archive entries, including descendants of selected directories.
void archive_delete(PanelProp *panel)
{
    int selected=panel->num_selected_files, count=0, error=0;
    Archive archive={0};
    const char **members=calloc((selected ? selected : 1)+1, sizeof(*members));
    if (!members) error=ENOMEM;
    if (!error && load_panel_archive(&archive, panel) != 0) error=errno;
    for (FileNode *file=panel->files; !error && file; file=file->next)
    {
        if (!strcmp(file->name, "..") || !(selected ? file->is_selected : !strcmp(file->name, panel->file_under_cursor))) continue;
        char member[CMD_MAX];
        if (archive_relative(member, panel, file->name) != 0 || !(members[count]=strdup(member))) error=errno;
        else count++;
    }
    if (!error && count && archive_change(&archive, NULL, NULL, members) != 0) error=errno;
    for (int i=0; i<count; i++) free((char *)members[i]);
    free(members);
    archive_free(&archive);
    if (error) show_errormsg(SPRINTF("Cannot delete archive items:\n%s", strerror(error)));
    else if (selected && count)
        for (FileNode *file=panel->files; file; file=file->next) select_file(panel, file, 0);
}
