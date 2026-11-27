#include "includes.h"
#include "types.h"
#include "globals.h"
#include "archive.h"

// Scan once for progress totals, then perform the requested operation on the same selection.
void run_file_operation(OperationFunc operation, char *target)
{
    operationContext context={0};
    panel_mass_action(countstats_operation, "", &context);
    if (context.abort) return;
    context.current_items=0;
    panel_mass_action(operation, target, &context);
}

// Reuse file operations for staged archive transfers without changing either panel.
int run_path_operation(OperationFunc operation, const char *source, const char *target, operationContext *context)
{
    WINDOW *saved_screen=dupwin(newscr);
    create_progress_dialog(1);
    int result=recursive_operation(source, "", context, countstats_operation);
    if (result == OPERATION_OK)
    {
        context->current_items=context->keep_item_selected=0;
        result=recursive_operation(source, target, context, operation);
        if (result == OPERATION_OK && context->keep_item_selected) result=OPERATION_SKIP;
    }
    update_progress_dialog_delta(NULL, 0, 0, NULL);
    delwin(progress);
    overwrite(saved_screen, newscr);
    delwin(saved_screen);
    wrefresh(newscr);
    return result;
}


// Share overwrite choices across regular files, symbolic links and renames.
int confirm_file_overwrite(const char *target, operationContext *context)
{
    if (context->confirm_all_no) return OPERATION_SKIP;
    if (context->confirm_all_yes) return OPERATION_OK;
    int button=show_dialog(SPRINTF("Target file exists:\n%s\nOverwrite this file?", target),
        (char *[]) {"Yes", "No", "All", "None", "Abort", NULL}, 0, NULL, 1, 0, 0);
    if (button == 3) context->confirm_all_yes=1;
    if (button == 1 || button == 3) return OPERATION_OK;
    if (button == 5) { context->abort=1; return OPERATION_ABORT; }
    if (button == 4) context->confirm_all_no=1;
    context->keep_item_selected=1;
    return OPERATION_SKIP;
}

// Handle all recoverable operation errors consistently; closing the dialog skips the item.
static int operation_error(char *message, operationContext *context)
{
    int error=errno;
    if (context->skip_all) return OPERATION_SKIP;
    int button=show_dialog(error ? SPRINTF("%s\n%s (%d)", message, strerror(error), error) : message,
        (char *[]) {"Skip", "Skip all", "Retry", "Abort", NULL}, 0, NULL, 1, 0, 0);
    if (button == 3) return OPERATION_RETRY;
    if (button == 4) { context->abort=1; return OPERATION_ABORT; }
    if (button == 2) context->skip_all=1;
    context->keep_item_selected=1;
    return OPERATION_SKIP;
}

// Reject truncation before a constructed path reaches any filesystem operation.
static int operation_path(char *result, const char *directory, const char *name)
{
    size_t length=strlen(directory);
    int written=snprintf(result, CMD_MAX, "%s%s%s", directory,
        length && directory[length-1] != '/' ? "/" : "", name);
    if (written < 0 || written >= CMD_MAX) { errno=ENAMETOOLONG; return -1; }
    return 0;
}

void create_symbolic_link(FileNode *current)
{
    if (!current) return;
    if (!strcmp(current->name, "..")) { show_errormsg("Cannot operate on \"..\""); return; }
    char target[CMD_MAX], name[CMD_MAX], path[CMD_MAX];
    PanelProp *other=active_panel == &left_panel ? &right_panel : &left_panel;
    if (operation_path(target, active_panel->path, current->name) != 0 ||
        operation_path(name, other->path, current->name) != 0) {
        show_errormsg("Symbolic link path is too long");
        return;
    }

    while (show_symlink_dialog(target, name)) {
        if (!target[0] || !name[0]) {
            show_errormsg("Target and symbolic link name must not be empty");
            continue;
        }
        if (operation_path(path, name[0] == '/' ? "" : active_panel->path, name) == 0 &&
            symlink(target, path) == 0) return;
        show_errormsg(SPRINTF("Cannot create symbolic link:\n%s\n%s", name, strerror(errno)));
    }
}

// Prepare a new link in a private sibling directory, then replace the old link atomically.
// A failed symlink or rename leaves the original entry in place.
static int replace_symbolic_link(const char *path, const char *target, const struct stat *original)
{
    char temporary_dir[CMD_MAX], temporary_link[CMD_MAX];
    if (operation_path(temporary_dir, active_panel->path, ".mc-symlink-XXXXXX") != 0) return -1;
    // Check both lengths before creating anything that needs cleanup.
    if (operation_path(temporary_link, temporary_dir, "link") != 0) return -1;
    if (!mkdtemp(temporary_dir)) return -1;
    operation_path(temporary_link, temporary_dir, "link");

    int error=0;
    if (symlink(target, temporary_link) != 0) error=errno;
    struct stat current;
    if (!error && lstat(path, &current) != 0) error=errno;
    if (!error && (!S_ISLNK(current.st_mode) || current.st_dev != original->st_dev || current.st_ino != original->st_ino))
        error=ESTALE;
    if (!error && rename(temporary_link, path) != 0) error=errno;
    if (error) unlink(temporary_link);
    rmdir(temporary_dir);
    errno=error;
    return error ? -1 : 0;
}

void edit_symbolic_link(FileNode *current)
{
    if (!current) return;
    char path[CMD_MAX], target[CMD_MAX], original_target[CMD_MAX];
    struct stat info;
    if (operation_path(path, active_panel->path, current->name) != 0 || lstat(path, &info) != 0) {
        show_errormsg(SPRINTF("Cannot inspect symbolic link:\n%s\n%s", current->name, strerror(errno)));
        return;
    }
    if (!S_ISLNK(info.st_mode)) {
        show_errormsg(SPRINTF("\"%s\" is not a symbolic link", current->name));
        return;
    }
    ssize_t length=readlink(path, target, sizeof(target));
    if (length < 0 || (size_t)length >= sizeof(target)) {
        show_errormsg(SPRINTF("Cannot read symbolic link:\n%s\n%s", current->name,
            length < 0 ? strerror(errno) : "Symbolic link target is too long"));
        return;
    }
    target[length]='\0';
    strcpy(original_target, target);
    while (show_edit_symlink_dialog(current->name, target)) {
        if (!target[0]) { show_errormsg("Symbolic link target must not be empty"); continue; }
        if (!strcmp(target, original_target)) return;
        if (replace_symbolic_link(path, target, &info) == 0) return;
        show_errormsg(SPRINTF("Cannot edit symbolic link:\n%s\n%s", current->name, strerror(errno)));
    }
}

// Chmod affects the chosen entries themselves, without descending into directories.
void change_file_permissions(FileNode *current)
{
    int selected=active_panel->num_selected_files > 0;
    int multiple=active_panel->num_selected_files > 1;
    if (!selected && !current) return;
    if (!selected && !strcmp(current->name, "..")) {
        show_errormsg("Cannot operate on \"..\"");
        return;
    }

    operationContext context={0};
    int action=CHMOD_SET, apply_all=0;
    mode_t mode=0, marked=0;
    for (FileNode *file=selected ? active_panel->files : current; file;
         file=selected ? file->next : NULL) {
        if ((selected && !file->is_selected) || !strcmp(file->name, "..")) continue;
        char path[CMD_MAX];
        struct stat info;
        int result;
        do {
            result=operation_path(path, active_panel->path, file->name);
            // Like chmod(2), stat follows a symbolic link to its target.
            if (!result) result=stat(path, &info);
            if (result) result=operation_error(SPRINTF("Cannot read permissions:\n%s", file->name), &context);
        } while (result == OPERATION_RETRY);
        if (context.abort) break;
        if (result != OPERATION_OK) continue;

        if (!apply_all) {
            mode=info.st_mode & 07777;
            marked=0;
            action=show_chmod_dialog(file->name, &info, &mode, &marked, multiple);
            if (action == CHMOD_CANCEL) break;
            apply_all=action != CHMOD_SET;
        }

        mode_t target=mode;
        if (action == CHMOD_MARKED_ALL) target=(info.st_mode & ~marked) | (mode & marked);
        if (action == CHMOD_SET_MARKED) target=info.st_mode | marked;
        if (action == CHMOD_CLEAR_MARKED) target=info.st_mode & ~marked;
        do {
            result=chmod(path, target & 07777);
            if (result) result=operation_error(SPRINTF("Cannot change permissions:\n%s", file->name), &context);
        } while (result == OPERATION_RETRY);
        if (context.abort) break;
        if (result == OPERATION_OK && selected) select_file(active_panel, file, 0);
    }
}

int panel_transfer_path(const char *directory, const char *name, const char *target,
    int count, char *source_path, char *target_path)
{
    if (operation_path(source_path, directory, name) != 0) return -1;
    target_path[0]='\0';
    if (!target || !target[0]) return 0;
    char base[CMD_MAX];
    if (operation_path(base, target[0] == '/' ? "" : directory, target) != 0) return -1;
    struct stat info;
    int exists=stat(base, &info) == 0;
    if (!exists && errno != ENOENT) return -1;
    if (exists && S_ISDIR(info.st_mode)) return operation_path(target_path, base, name);
    if (count > 1) { errno=ENOTDIR; return -1; }
    return operation_path(target_path, "", base);
}

// Match whole path components, including the special case of the root directory.
static int path_contains(const char *directory, const char *path)
{
    size_t length=strlen(directory);
    while (length > 1 && directory[length-1] == '/') length--;
    return length && !strncmp(directory, path, length) &&
        (path[length] == '\0' || path[length] == '/' || (length == 1 && directory[0] == '/'));
}

// A not-yet-created destination is checked through its nearest existing ancestor.
// realpath also catches destinations reached through symlinks or "..".
int target_inside_source(const char *source, const char *target)
{
    char *resolved_source=realpath(source, NULL);
    if (!resolved_source) return -1;
    char *candidate=strdup(target), *resolved_target=NULL;
    if (!candidate) { int error=errno; free(resolved_source); errno=error; return -1; }
    for (;;)
    {
        resolved_target=realpath(candidate[0] ? candidate : ".", NULL);
        if (resolved_target || errno != ENOENT || !candidate[0] || !strcmp(candidate, "/")) break;
        size_t length=strlen(candidate);
        while (length > 1 && candidate[length-1] == '/') candidate[--length]='\0';
        char *slash=strrchr(candidate, '/');
        if (!slash) candidate[0]='\0';
        else slash[slash == candidate]='\0';
    }
    int error=errno;
    int inside=resolved_target ? path_contains(resolved_source, resolved_target) : -1;
    free(resolved_target);
    free(candidate);
    free(resolved_source);
    errno=error;
    return inside;
}

static int operation_percent(off_t current, off_t total)
{
    if (current <= 0 || total <= 0) return 0;
    if (current >= total) return 100;
    if (current <= INT64_MAX/100) return current*100/total;
    // Avoid overflow even for sizes near the upper limit of a 64-bit off_t.
    int low=0, high=100;
    while (high-low > 1)
    {
        int middle=(low+high)/2;
        off_t threshold=(total/100)*middle+((total%100)*middle+99)/100;
        if (current >= threshold) low=middle;
        else high=middle;
    }
    return low;
}

int panel_mass_action(OperationFunc operation, char *tgt, operationContext *context) {
    int err = 0;
    char source_path[CMD_MAX] = {0};
    char target_path[CMD_MAX] = {0};
    FileNode *unselect_item = NULL;

    WINDOW *saved_screen;
    saved_screen = dupwin(newscr);

    create_progress_dialog(1);

    if (active_panel->num_selected_files == 0) {

        FileNode *current = active_panel->files;
        while (current != NULL) {
            if (strcmp(current->name, active_panel->file_under_cursor) == 0) {
                current->is_selected = 1;
                active_panel->num_selected_files = 1;
                active_panel->bytes_selected_files = current->size;
                unselect_item = current;
                break;
            }
            current = current->next;
        }
    }

    int initial_num_selected = active_panel->num_selected_files;

    // process selected files
    FileNode *current = active_panel->files;
    while (current != NULL) {
        if (current->is_selected) {
            context->keep_item_selected = 0;
            int prepared;
            do {
                prepared=panel_transfer_path(active_panel->path, current->name, tgt,
                    initial_num_selected, source_path, target_path);
                if (prepared) err=operation_error("Cannot prepare source or target path", context);
            } while (prepared && err == OPERATION_RETRY);
            if (!prepared)
                err = recursive_operation(source_path, target_path, context, operation);
            else context->keep_item_selected=1;
            if (context->abort == 1) break;
            if (err == OPERATION_OK && context->keep_item_selected == 0) {
                if (current->is_selected) {
                    active_panel->num_selected_files--;
                }
                current->is_selected = 0;
            }
        }
        current = current->next;
    }

    if (unselect_item != NULL) {
        unselect_item->is_selected = 0;
        active_panel->num_selected_files = 0;
        active_panel->bytes_selected_files = 0;
    }

    update_progress_dialog_delta(NULL, 0, 0, NULL); // reset internal count of lines, and internal time counter
    delwin(progress); // was created by create_progress_dialog

    overwrite(saved_screen, newscr);
    delwin(saved_screen);
    wrefresh(newscr);
    return 0;
}


int recursive_operation(const char *src, const char *tgt, operationContext *context, OperationFunc operation) {
    int ret;
    context->current_items++;

    // try the operation right away
    ret = operation(src, tgt, context);
    if (context->abort == 1) return OPERATION_ABORT;

    if (ret == OPERATION_OK || ret == OPERATION_SKIP) return ret;
    if (ret != OPERATION_PARENT_OK_PROCESS_CHILDS && ret != OPERATION_RETRY_AFTER_CHILDS) return ret;
    if (ret == OPERATION_PARENT_OK_PROCESS_CHILDS || ret == OPERATION_RETRY_AFTER_CHILDS) {
        // Recursive operation on a directory is needed for further processing
        struct stat statbuf = {0};
        if (lstat(src, &statbuf) != 0) return operation_error(SPRINTF("Cannot stat:\n%s", src), context);
        if (S_ISDIR(statbuf.st_mode)) {
            DIR *dir = opendir(src);
            while (!dir)
            {
                int decision=operation_error(SPRINTF("Cannot read directory:\n%s", src), context);
                if (decision != OPERATION_RETRY) return decision;
                dir=opendir(src);
            }
            struct dirent *entry;
            int result=OPERATION_OK;
            for (;;) {
                errno=0;
                entry=readdir(dir);
                if (!entry) { if (errno) result=operation_error(SPRINTF("Cannot read directory:\n%s", src), context); break; }
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
                char source_path[CMD_MAX];
                char target_path[CMD_MAX];
                int path_result;
                do {
                    path_result=operation_path(source_path, src, entry->d_name);
                    if (!path_result)
                    {
                        target_path[0]='\0';
                        if (tgt[0]) path_result=operation_path(target_path, tgt, entry->d_name);
                    }
                    if (path_result) path_result=operation_error("Directory entry path is too long", context);
                } while (path_result == OPERATION_RETRY);
                if (path_result) { result=path_result; if (context->abort) break; continue; }
                int child_result=recursive_operation(source_path, target_path, context, operation);
                if (child_result != OPERATION_OK) result=child_result;
                if (context->abort == 1) { closedir(dir); return OPERATION_ABORT; }
            }
            closedir(dir);
            if (result != OPERATION_OK) { context->keep_item_selected=1; return result; }
            if (ret == OPERATION_RETRY_AFTER_CHILDS) {
                // try again the initial src
                ret = operation(src, tgt, context);
                if (context->abort == 1) return OPERATION_ABORT;
                if (ret != OPERATION_OK) return ret;
            }
        }
    }

    // A cross-filesystem move must preserve metadata before removing any source.
    if (operation == copy_operation && context->moving)
    {
        for (;;)
        {
            struct stat source;
            if (lstat(src, &source) == 0)
            {
                struct timespec times[]={source.st_atim, source.st_mtim};
                if (lchown(tgt, source.st_uid, source.st_gid) == 0 &&
                    (S_ISLNK(source.st_mode) || chmod(tgt, source.st_mode & 07777) == 0) &&
                    utimensat(AT_FDCWD, tgt, times, AT_SYMLINK_NOFOLLOW) == 0) break;
            }
            int decision=operation_error(SPRINTF("Cannot preserve metadata:\n%s", tgt), context);
            if (decision != OPERATION_RETRY) return decision;
        }
    }

    return OPERATION_OK;
}




int countstats_operation(const char *src, const char *tgt, operationContext *context) {

    struct stat statbuf;
    if (lstat(src, &statbuf) != -1) {
        context->total_items++;
        if (!S_ISDIR(statbuf.st_mode)) {
           context->total_size += statbuf.st_size;
        }
    }
    char infotext[CMD_MAX];
    char num[30];

    context->keep_item_selected = 1; // don't unselect items on stat
    format_number(context->total_size, num);
    sprintf(infotext, "Items: %lld\nSize: %s bytes", (long long)context->total_items, num);

    int delta = update_progress_dialog_delta(SPRINTF("Scanning %s", src), 0, 0, infotext);
    if (delta == 2) {
        context->abort = 1;
        return OPERATION_ABORT;
    }

    return OPERATION_PARENT_OK_PROCESS_CHILDS;
}



int delete_operation(const char *src, const char *tgt, operationContext *context) {
    // tgt is ignored for delete operation
    int ret = OPERATION_RETRY;
    int btn = 0;
    errno = 0;

    int delta = update_progress_dialog_delta(SPRINTF("Delete\n%s", src), 100, operation_percent(context->current_items, context->total_items), NULL);
    if (delta == 2) {
        context->abort = 1;
        return OPERATION_ABORT;
    }

    while (ret == OPERATION_RETRY) {

        struct stat statbuf;
        ret = lstat(src, &statbuf);
        if (ret != 0) {
            ret=operation_error(SPRINTF("Stat failed for \"%s\"", src), context);
            if (ret != OPERATION_RETRY) return ret;
            continue;
        }

        if (context->can_delete && !context->can_delete(src, &statbuf, context->data))
        {
            show_errormsg(SPRINTF("Cannot remove changed source:\n%s", src));
            return OPERATION_SKIP;
        }

        if (S_ISDIR(statbuf.st_mode)) {
            ret = rmdir(src);
            if (ret == 0) return OPERATION_OK;

            // if error is directory not empty, ask user to delete subdirectories
            if (errno == ENOTEMPTY || errno == EEXIST) {
                // directory not empty, ask user what to do next
                btn = 0;
                int prefix_already_matches = 0;
                if (context->confirm_all_yes == 1) {
                    btn = 1;
                }
                if (path_contains(context->confirm_yes_prefix, src)) {
                    btn = 1;
                    prefix_already_matches = 1;
                }
                if (context->confirm_all_no == 1) {
                    btn = 2;
                }

                if (btn == 0) {
                    char title[CMD_MAX] = {};
                    snprintf(title, sizeof(title), "Directory \"%s\" not empty.\nDelete it recursively?\n", src);
                    btn = show_dialog(title, (char *[]) {"Yes", "No", "All", "None", "Abort", NULL}, 0, NULL, 1, 0, 0);
                }

                if (btn == 1) { // yes
                    if (!prefix_already_matches) {
                        snprintf(context->confirm_yes_prefix, sizeof(context->confirm_yes_prefix), "%s", src);
                    }
                    return OPERATION_RETRY_AFTER_CHILDS;
                } else if (btn <= 0 || btn == 2) { // no
                    context->keep_item_selected = 1;
                    return OPERATION_SKIP;
                } else if (btn == 3) { // all
                    context->confirm_all_yes = 1;
                    return OPERATION_RETRY_AFTER_CHILDS;
                } else if (btn == 4) { // none
                    context->keep_item_selected = 1;
                    context->confirm_all_no = 1;
                    return OPERATION_SKIP;
                } else if (btn == 5) { // abort
                    context->abort = 1;
                    return OPERATION_SKIP;
                }
            } else {
                ret=operation_error(SPRINTF("Cannot remove \"%s\"", src), context);
                if (ret != OPERATION_RETRY) return ret;
            }
        } else {
            if (unlink(src) == 0) return OPERATION_OK;
            ret=operation_error(SPRINTF("Cannot remove \"%s\"", src), context);
            if (ret != OPERATION_RETRY) return ret;
        }
    }
    return OPERATION_OK;
}


// Compare the identity of an opened file regardless of the path used.
static int same_inode(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

// A nested target alias can point to the source archive or its current replacement.
static int protected_copy_target(const operationContext *context, const struct stat *target)
{
    if (!context->protected_file) return 0;
    struct stat current;
    return same_inode(target, context->protected_file) ||
        (stat(context->protected_path, &current) == 0 && same_inode(target, &current));
}

int copy_operation(const char *src, const char *tgt, operationContext *context) {
    int ret = OPERATION_RETRY;
    errno = 0; // reset

    int delta = update_progress_dialog_delta(SPRINTF("Copying\n%s\nTo\n%s", src, tgt), 0, operation_percent(context->current_items, context->total_items), NULL);
    if (delta == 2) {
        context->abort = 1;
        return OPERATION_ABORT;
    }

    while (ret == OPERATION_RETRY) {

        char errmsg[CMD_MAX] = {0};
        int target_exists = 1;

        do {
            struct stat statbufsrc;
            if (lstat(src, &statbufsrc) != 0) {
                snprintf(errmsg, sizeof(errmsg), "Stat operation failed for %s", src);
                break;
            }

            struct stat statbuftgt;
            if (lstat(tgt, &statbuftgt) != 0) {
                if (errno == ENOENT) {
                    target_exists = 0;
                } else { // other error
                    snprintf(errmsg, sizeof(errmsg), "Stat operation failed for %s", tgt);
                    break;
                }
            }

            // Reject identical entries before overwriting or descending into directories.
            if (target_exists && same_inode(&statbufsrc, &statbuftgt))
            {
                errno=EINVAL;
                snprintf(errmsg, sizeof(errmsg), "Source and target are the same file:\n%s", src);
                break;
            }

            if (S_ISDIR(statbufsrc.st_mode))
            {
                int inside=target_inside_source(src, tgt);
                if (inside != 0)
                {
                    if (inside > 0) errno=EINVAL;
                    snprintf(errmsg, sizeof(errmsg), inside > 0 ?
                        "Cannot copy a directory into itself:\n%s" : "Cannot resolve target path:\n%s", tgt);
                    break;
                }
            }

            // source is a regular file
            if (S_ISREG(statbufsrc.st_mode)) {

                if (target_exists && S_ISDIR(statbuftgt.st_mode)) {
                    snprintf(errmsg, sizeof(errmsg), "Cannot overwrite directory\n%s\nwith a file\n%s", tgt, src);
                    break;
                }

                int src_fd = open(src, O_RDONLY);
                if (src_fd == -1) {
                    snprintf(errmsg, sizeof(errmsg), "Cannot open source file for reading:\n%s", src);
                    break;
                }

                int tgt_fd = open(tgt, O_WRONLY | O_CREAT | O_EXCL, statbufsrc.st_mode);
                if (tgt_fd == -1) {
                    if (errno == EEXIST) {
                        int decision=confirm_file_overwrite(tgt, context);
                        if (decision != OPERATION_OK) { close(src_fd); return decision; }
                        tgt_fd=open(tgt, O_WRONLY | O_CREAT, statbufsrc.st_mode);
                        if (tgt_fd == -1) {
                            close(src_fd);
                            snprintf(errmsg, sizeof(errmsg), "Cannot open target file for writing:\n%s", tgt);
                            break;
                        }
                    } else {
                        close(src_fd);
                        snprintf(errmsg, sizeof(errmsg), "Cannot open target file for writing:\n%s", tgt);
                        break;
                    }
                }

                // Compare opened files too: the target may be a symlink or change after lstat.
                struct stat opened_src, opened_tgt;
                if (fstat(src_fd, &opened_src) != 0 || fstat(tgt_fd, &opened_tgt) != 0)
                    snprintf(errmsg, sizeof(errmsg), "Cannot stat opened files:\n%s\n%s", src, tgt);
                else if (same_inode(&opened_src, &opened_tgt))
                {
                    errno=EINVAL;
                    snprintf(errmsg, sizeof(errmsg), "Source and target are the same file:\n%s", src);
                }
                else if (protected_copy_target(context, &opened_tgt))
                {
                    errno=EINVAL;
                    snprintf(errmsg, sizeof(errmsg), "Cannot overwrite source archive:\n%s", context->protected_path);
                }
                else if (ftruncate(tgt_fd, 0) != 0)
                    snprintf(errmsg, sizeof(errmsg), "Cannot truncate target file:\n%s", tgt);

                if (errmsg[0])
                {
                    close(src_fd);
                    close(tgt_fd);
                    break;
                }

                char buffer[16384];
                ssize_t bytes = 0;
                off_t total_bytes = 0;
                while ((bytes = read(src_fd, buffer, sizeof(buffer))) > 0) {
                    ssize_t offset=0;
                    while (offset < bytes)
                    {
                        ssize_t written=write(tgt_fd, buffer+offset, bytes-offset);
                        if (written < 0 && errno == EINTR) continue;
                        if (written <= 0) { if (!written) errno=EIO; break; }
                        offset+=written;
                    }
                    if (offset != bytes) {
                        close(src_fd);
                        close(tgt_fd);
                        snprintf(errmsg, sizeof(errmsg), "Cannot write data to:\n%s", tgt);
                        break;
                    }
                    total_bytes += bytes;
                    int delta = update_progress_dialog_delta(SPRINTF("Copying\n%s\nTo\n%s", src, tgt), operation_percent(total_bytes, statbufsrc.st_size), operation_percent(context->current_items, context->total_items), NULL);
                    if (delta > 0) {
                        close(src_fd);
                        close(tgt_fd);
                        int answer = show_dialog(SPRINTF("Incomplete file was retrieved. Keep it?\n%s", tgt), (char *[]) {"Keep it", "Delete", NULL}, 1, NULL, 1, 0, 0);
                        if (answer == 2) unlink(tgt);
                        if (delta == 2) {
                            context->abort = 1;
                            return OPERATION_ABORT;
                        }
                        return OPERATION_SKIP;
                    }
                }

                if (strlen(errmsg) > 0) break; // second level break

                if (bytes == -1) {
                    // Handle error
                    close(src_fd);
                    close(tgt_fd);
                    snprintf(errmsg, sizeof(errmsg), "Cannot read data from:\n%s", src);
                    break;
                }

                update_progress_dialog_delta(SPRINTF("Copying\n%s\nTo\n%s", src, tgt), operation_percent(total_bytes, statbufsrc.st_size), operation_percent(context->current_items, context->total_items), NULL);

                int finish_error=context->moving && fsync(tgt_fd) != 0 ? errno : 0;
                close(src_fd);
                if (close(tgt_fd) != 0 && !finish_error) finish_error=errno;
                if (finish_error) { errno=finish_error; snprintf(errmsg, sizeof(errmsg), "Cannot finish writing:\n%s", tgt); break; }
                ret = 0;
            }
            // source is a directory
            else if (S_ISDIR(statbufsrc.st_mode)) {
                if (target_exists && S_ISDIR(statbuftgt.st_mode)) {
                    // do not overwrite existing directory
                    ret = 0;
                } else if (mkdir(tgt, statbufsrc.st_mode | (context->moving ? S_IRWXU : 0)) == -1) {
                    snprintf(errmsg, sizeof(errmsg), "Failed to create directory:\n%s", tgt);
                    break;
                } else {
                    ret = 0;
                }
            }
            // source is a symlink
            else if (S_ISLNK(statbufsrc.st_mode)) {
                char buffer[CMD_MAX];
                ssize_t len = readlink(src, buffer, sizeof(buffer) - 1);
                if (len == -1) {
                    snprintf(errmsg, sizeof(errmsg), "Failed to read symbolic link from\n%s", src);
                    break;
                }
                buffer[len] = '\0';

                if (target_exists) {
                    int decision=confirm_file_overwrite(tgt, context);
                    if (decision != OPERATION_OK) return decision;
                    if (unlink(tgt) == -1) {
                        snprintf(errmsg, sizeof(errmsg), "Failed to remove existing target file\n%s", tgt);
                        break;
                    }
                }

                if (symlink(buffer, tgt) == -1) {
                    snprintf(errmsg, sizeof(errmsg), "Failed to create symbolic link\n%s", tgt);
                    break;
                } else {
                    ret = 0;
                }
            }
            // source is a character device or block device
            else if (S_ISCHR(statbufsrc.st_mode) || S_ISBLK(statbufsrc.st_mode)) {
                if (mknod(tgt, statbufsrc.st_mode, statbufsrc.st_rdev) == -1) {
                    snprintf(errmsg, sizeof(errmsg), "Failed to create special file\n%s", tgt);
                    break;
                } else {
                    ret = 0;
                }
            }
            else if (S_ISFIFO(statbufsrc.st_mode)) {
                if (mkfifo(tgt, statbufsrc.st_mode) != 0) { snprintf(errmsg, sizeof(errmsg), "Cannot create FIFO:\n%s", tgt); break; }
            }
            else { errno=ENOTSUP; snprintf(errmsg, sizeof(errmsg), "Unsupported file type:\n%s", src); }
        } while (false);


        if (errmsg[0]) {
            ret=operation_error(errmsg, context);
            if (ret == OPERATION_RETRY) continue;
            return ret;
        }

        return OPERATION_PARENT_OK_PROCESS_CHILDS;
    }

    return 0;
}


int move_operation(const char *src, const char *tgt, operationContext *context) {
    int ret = OPERATION_RETRY;
    errno = 0; // reset

    int delta = update_progress_dialog_delta(SPRINTF("Renaming\n%s\nTo\n%s", src, tgt), 0, operation_percent(context->current_items, context->total_items), NULL);
    if (delta == 2) {
        context->abort = 1;
        return OPERATION_ABORT;
    }

    while (ret == OPERATION_RETRY) {
        // Prefer atomic no-replace without requiring recent glibc or kernel headers.
        ret=-1;
        errno=ENOSYS;
#if defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
        ret=syscall(SYS_renameat2, AT_FDCWD, src, AT_FDCWD, tgt, RENAME_NOREPLACE);
#endif
        int rename_unsupported=errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP;
        if (ret != 0 && rename_unsupported)
        {
            // Portable fallback: another process can create the target after this check.
            struct stat target_stat;
            if (lstat(tgt, &target_stat) == 0) errno=EEXIST;
            else if (errno == ENOENT) ret=rename(src, tgt);
        }
        if (ret != 0 && errno == EEXIST)
        {
            int decision=confirm_file_overwrite(tgt, context);
            if (decision != OPERATION_OK) return decision;
            ret=rename(src, tgt);
        }
        if (ret == 0) return OPERATION_OK;
        if (errno == EXDEV)
        {
            operationContext copy=*context;
            copy.moving=1;
            copy.keep_item_selected=0;
            if (copy.current_items) copy.current_items--;
            ret=recursive_operation(src, tgt, &copy, copy_operation);
            *context=copy;
            if (ret != OPERATION_OK || copy.abort || copy.keep_item_selected)
            { context->keep_item_selected=1; return ret == OPERATION_OK ? OPERATION_SKIP : ret; }
            operationContext remove={.confirm_all_yes=1, .skip_all=context->skip_all};
            ret=recursive_operation(src, "", &remove, delete_operation);
            context->abort=remove.abort;
            context->skip_all=remove.skip_all;
            if (ret != OPERATION_OK) context->keep_item_selected=1;
            return ret;
        }
        ret=operation_error(SPRINTF("Failed to rename\n%s\nTo\n%s", src, tgt), context);
        if (ret != OPERATION_RETRY) return ret;
    }
    return OPERATION_OK;
}



// Another caller may create the directory between the check and mkdir.
static int mkdir_if_missing(const char *path, mode_t mode)
{
    if (mkdir(path, mode) == 0) return 0;
    int error=errno;
    struct stat st;
    if (error == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
    return error;
}

int mkdir_recursive(const char *path, mode_t mode) {
    struct stat st;
    if (!path || !path[0]) return ENOENT;

    // Check if the directory exists and is really a directory
    if (stat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return 0; // Directory already exists
        } else {
            return EEXIST; // Path exists but is not a directory
        }
    } else if (errno != ENOENT) {
        // If the error is not "no such file or directory", return with an error
        return errno;
    }

    // try mkdir directly, if OK return
    int error=mkdir_if_missing(path, mode);
    if (error != ENOENT) return error;

    // Keep the complete requested path when creating missing parent directories.
    char *tmp=strdup(path);
    if (!tmp) return errno;
    size_t len=strlen(tmp);
    while (len > 1 && tmp[len-1] == '/') tmp[--len]='\0';
    error=0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (stat(tmp, &st) != 0) error=errno == ENOENT ? mkdir_if_missing(tmp, mode) : errno;
            else if (!S_ISDIR(st.st_mode)) error=ENOTDIR;
            *p = '/';
            if (error) break;
        }
    }

    if (!error) error=mkdir_if_missing(tmp, mode);
    free(tmp);
    return error;
}


int file_exists(const char *path) {
    struct stat info;
    return lstat(path, &info) == 0;
}
