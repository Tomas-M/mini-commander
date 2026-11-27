#ifndef ARCHIVE_H
#define ARCHIVE_H

typedef struct {
    char *path, *name; // Canonical member path and the packer's original spelling.
    off_t size;
    time_t mtime;
    mode_t mode;
} ArchiveEntry;

typedef struct {
    char *path;
    ArchiveEntry *entries;
    size_t count;
    int format;
    struct stat info;
} Archive;

int archive_format(const char *path);
int archive_load(Archive *archive, const char *path);
void archive_free(Archive *archive);
int archive_extract(const Archive *archive, const ArchiveEntry *entry, int fd);
int archive_writable(const Archive *archive);
int archive_change(const Archive *archive, const char *directory, const char *add, const char *remove);
int archive_contains(const char *parent, const char *path);
const ArchiveEntry *archive_section(const Archive *archive, const char *path);
int archive_stage(char *directory);
void archive_discard(const char *directory);

int archive_list(PanelProp *panel);
int archive_open(PanelProp *panel, const FileNode *file);
int archive_directory(PanelProp *panel, char *path);
int set_panel_directory(PanelProp *panel, const char *path, size_t archive_root);
void archive_view(const PanelProp *panel, const FileNode *file, int editing);
int archive_transfer(PanelProp *source, PanelProp *other, const char *target, int moving);
int archive_mkdir(PanelProp *panel, const char *target);
void archive_delete(PanelProp *panel);

int panel_transfer_path(const char *directory, const char *name, const char *target,
    int count, char *source, char *destination);
int run_path_operation(OperationFunc operation, const char *source, const char *target, int moving);
int confirm_file_overwrite(const char *target, operationContext *context);

#endif
