#ifndef ARCHIVE_H
#define ARCHIVE_H

typedef struct {
    char *path, *name; // Canonical member path and the packer's original spelling.
    off_t size;
    time_t mtime;
    mode_t mode;
    size_t order;
} ArchiveEntry;

typedef struct {
    const ArchiveEntry *entry;
    char *path;
} ArchiveOutput;

typedef struct {
    char *path;
    const char *compressor;
    ArchiveEntry *entries;
    size_t count;
    int format;
    struct stat info;
} Archive;

int archive_format(const char *path);
int archive_load(Archive *archive, const char *path);
void archive_free(Archive *archive);
int archive_extract(const Archive *archive, const ArchiveEntry *entry, int fd);
int archive_extract_batch(const Archive *archive, ArchiveOutput *outputs, size_t count);
int archive_writable(const Archive *archive);
int archive_change(Archive *archive, const char *directory, const char *const *add, const char *const *remove);
int archive_update(Archive *archive, const char *directory, const char *const *add,
    const char *const *remove, const char *reload_path);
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
int target_inside_source(const char *source, const char *target);
int run_path_operation(OperationFunc operation, const char *source, const char *target, operationContext *context);
int confirm_file_overwrite(const char *target, operationContext *context);

#endif
