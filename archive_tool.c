#include "includes.h"
#include "types.h"
#include "archive.h"
#include <sys/file.h>

enum { ARC_TAR=1, ARC_COMPRESSED_TAR, ARC_GZIP, ARC_XZ, ARC_ZIP, ARC_7Z, ARC_OTHER };
enum { ARC_KIND=7, ARC_ALT_7Z=8, ARC_ALT_7ZA=16, ARC_AMBIGUOUS=32, ARC_ZIP_SEVEN=64 };

typedef struct { const char *suffix; int kind; const char *compressor; } ArchiveFormat;

// Match compound extensions before trying the single-stream formats.
static const ArchiveFormat *archive_format_info(const char *path)
{
    static const ArchiveFormat formats[]={
        {".tar",ARC_TAR,NULL}, {".tar.gz",ARC_COMPRESSED_TAR,"gzip"}, {".tgz",ARC_COMPRESSED_TAR,"gzip"},
        {".tar.xz",ARC_COMPRESSED_TAR,"xz"}, {".txz",ARC_COMPRESSED_TAR,"xz"},
        {".tar.bz2",ARC_COMPRESSED_TAR,"bzip2"}, {".tbz2",ARC_COMPRESSED_TAR,"bzip2"}, {".tbz",ARC_COMPRESSED_TAR,"bzip2"},
        {".tar.zst",ARC_COMPRESSED_TAR,"zstd"}, {".tzst",ARC_COMPRESSED_TAR,"zstd"},
        {".tar.lzma",ARC_COMPRESSED_TAR,"lzma"}, {".tar.lz",ARC_COMPRESSED_TAR,"lzip"},
        {".tar.z",ARC_COMPRESSED_TAR,"compress"}, {".taz",ARC_COMPRESSED_TAR,"compress"},
        {".gz",ARC_GZIP,NULL}, {".gzip",ARC_GZIP,NULL}, {".xz",ARC_XZ,NULL}, {".zip",ARC_ZIP,NULL}, {".7z",ARC_7Z,NULL},
        {".rar",ARC_OTHER,NULL}, {".cab",ARC_OTHER,NULL}, {".cpio",ARC_OTHER,NULL}, {".ar",ARC_OTHER,NULL},
        {".deb",ARC_OTHER,NULL}, {".rpm",ARC_OTHER,NULL}, {".iso",ARC_OTHER,NULL},
        {".bz2",ARC_OTHER,NULL}, {".zst",ARC_OTHER,NULL}, {".lzma",ARC_OTHER,NULL}, {".wim",ARC_OTHER,NULL}
    };
    size_t length=strlen(path);
    for (size_t i=0; i<sizeof(formats)/sizeof(*formats); i++)
    {
        size_t suffix=strlen(formats[i].suffix);
        if (length >= suffix && !strcasecmp(path+length-suffix, formats[i].suffix)) return &formats[i];
    }
    return NULL;
}

// Recognize archive extensions for the panels.
int archive_format(const char *path)
{
    const ArchiveFormat *format=archive_format_info(path);
    return format ? format->kind : 0;
}

// Resolve PATH before selecting a staging directory for the child process.
static char *archive_program(const char *tool)
{
    const char *path=getenv("PATH");
    if (!path) path="/bin:/usr/bin";
    do
    {
        size_t length=strcspn(path, ":");
        char candidate[CMD_MAX];
        int written=length ? snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)length, path, tool) :
            snprintf(candidate, sizeof(candidate), "./%s", tool);
        struct stat info;
        if (written > 0 && (size_t)written < sizeof(candidate) && access(candidate, X_OK) == 0 &&
            stat(candidate, &info) == 0 && S_ISREG(info.st_mode))
            return realpath(candidate, NULL);
        path+=length;
    } while (*path++ == ':');
    errno=ENOENT;
    return NULL;
}

// Start tools with literal arguments and keep terminal output and prompts private.
static pid_t archive_start(const char *const argv[], const char *directory, int input, int output)
{
    char *program=archive_program(argv[0]);
    if (!program) return -1;
    pid_t child=fork();
    if (child < 0) { free(program); return -1; }
    if (!child)
    {
        int null=open("/dev/null", O_RDWR);
        if (null < 0 || dup2(input < 0 ? null : input, STDIN_FILENO) < 0 || dup2(null, STDERR_FILENO) < 0 ||
            dup2(output < 0 ? null : output, STDOUT_FILENO) < 0) _exit(126);
        if (null > STDERR_FILENO) close(null);
        if (directory && chdir(directory) != 0) _exit(126);
        if (!strcmp(argv[0], "tar") || !strcmp(argv[0], "gzip")) setenv("LC_ALL", "C", 1);
        unsetenv("TAR_OPTIONS");
        unsetenv("GZIP");
        unsetenv("XZ_OPT");
        unsetenv("XZ_DEFAULTS");
        unsetenv("BZIP");
        unsetenv("BZIP2");
        unsetenv("ZIP");
        unsetenv("ZIPOPT");
        unsetenv("UNZIP");
        unsetenv("UNZIPOPT");
        unsetenv("ZIPINFO");
        unsetenv("ZIPINFOOPT");
        execv(program, (char *const *)argv);
        _exit(errno == ENOENT ? 127 : 126);
    }
    free(program);
    return child;
}

// Check an external tool's status without sending its output to the terminal.
static int archive_wait(pid_t child, int unzip_list)
{
    if (child < 0) return -1;
    int status;
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return -1;
    if (WIFEXITED(status))
    {
        if (WEXITSTATUS(status) == 0) return 0;
        if (WEXITSTATUS(status) == 127) { errno=ENOENT; return -1; }
        if (WEXITSTATUS(status) == 1 && unzip_list)
        { errno=EAGAIN; return -1; }
    }
    errno=EIO;
    return -1;
}

// Run ordinary archive commands to completion.
static int archive_command(const char *const argv[], const char *directory, int output)
{
    return archive_wait(archive_start(argv, directory, -1, output),
        !strcmp(argv[0], "unzip") && !strcmp(argv[1], "-Z"));
}

// UnZip expands wildcards in the archive argument itself, so pass an open file.
static int zip_list(const char *path, int output)
{
    int source=open(path, O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if (source < 0) return -1;
    struct stat info;
    if (fstat(source, &info) < 0 || !S_ISREG(info.st_mode))
    { close(source); errno=EINVAL; return -1; }
    char input[32];
    snprintf(input, sizeof(input), "/proc/self/fd/%d", source);
    int result=archive_command((const char *[]){"unzip","-Z","-lT",input,NULL}, NULL, output);
    int error=errno;
    close(source);
    errno=error;
    return result;
}

// Quote wildcard characters and express a leading dash as a one-character match.
static int zip_pattern(char *pattern, const char *name)
{
    char *out=pattern;
    if (*name == '-') { memcpy(out, "[-]", 3); out+=3; name++; }
    for (; *name; name++)
    {
        if (out-pattern >= CMD_MAX*2-2) { errno=ENAMETOOLONG; return -1; }
        if (strchr("*?[]\\", *name)) *out++='\\';
        *out++=*name;
    }
    *out='\0';
    return 0;
}

// 7zz is the current standalone binary, with 7z and 7za used by other packages.
static const char *seven_command(const Archive *archive)
{
    if (archive->format & ARC_ALT_7Z) return "7z";
    return archive->format & ARC_ALT_7ZA ? "7za" : "7zz";
}

// Select the explicit writer format, including for the temporary archive.
static const char *seven_type(const Archive *archive)
{
    int kind=archive->format & ARC_KIND;
    if (kind == ARC_ZIP) return "-tzip";
    return kind == ARC_7Z ? "-t7z" : "-t*";
}

// Drop redundant dot/slash components and discard members outside the virtual root.
static size_t archive_canonical(char *path, const char *name)
{
    if (name[0] == '/') return 0;
    size_t used=0;
    while (*name)
    {
        size_t length=strcspn(name, "/");
        if (length == 2 && !strncmp(name, "..", 2)) return 0;
        if (length && !(length == 1 && name[0] == '.'))
        {
            if (length >= CMD_MAX-used-1) return 0;
            if (used) path[used++]='/';
            memcpy(path+used, name, length);
            used+=length;
        }
        name+=length;
        if (*name) name++;
    }
    path[used]='\0';
    return used;
}

// Grow the listing geometrically while retaining the literal name for tool arguments.
static int archive_entry(Archive *archive, size_t *capacity, const char *name, off_t size, time_t mtime, mode_t mode)
{
    char path[CMD_MAX];
    if (!archive_canonical(path, name)) return 0;
    if (archive->count == *capacity)
    {
        if (*capacity > SIZE_MAX/2/sizeof(*archive->entries)) { errno=ENOMEM; return -1; }
        size_t next=*capacity ? *capacity*2 : 32;
        ArchiveEntry *entries=realloc(archive->entries, next*sizeof(*entries));
        if (!entries) return -1;
        archive->entries=entries;
        *capacity=next;
    }
    ArchiveEntry entry={.path=strdup(path), .name=strdup(name), .size=size, .mtime=mtime, .mode=mode,
        .order=archive->count};
    if (!entry.path || !entry.name) { free(entry.path); free(entry.name); return -1; }
    archive->entries[archive->count++]=entry;
    return 0;
}

// Read the fixed numeric part of the tool's date without locale-dependent scanf.
static time_t archive_time(const char *text)
{
    const char *separators="-- ::";
    int values[6];
    char *end;
    for (int i=0; i<6; i++)
    {
        long value=strtol(text, &end, 10);
        if (text == end || value < 0 || value > 9999) return 0;
        values[i]=value;
        if (i == 5) break;
        if (*end != separators[i]) return 0;
        text=end+1;
    }
    struct tm date={.tm_year=values[0]-1900, .tm_mon=values[1]-1, .tm_mday=values[2],
        .tm_hour=values[3], .tm_min=values[4], .tm_sec=values[5], .tm_isdst=-1};
    if (*end == '.') end+=1+strspn(end+1, "0123456789");
    return *end == 'Z' ? timegm(&date) : mktime(&date);
}

// Decode the GNU tar escape quoting without interpreting the result as shell text.
static void tar_unescape(char *name)
{
    char *output=name;
    while (*name)
    {
        unsigned char value=*name++;
        if (value == '\\' && *name)
        {
            value=*name++;
            if (value >= '0' && value <= '7')
            {
                for (int i=1; i<3 && *name >= '0' && *name <= '7'; i++) value=value*8+(*name++-'0');
            }
            else
            {
                const char *escapes="abfnrtv";
                const char *escape=strchr(escapes, value);
                if (escape) value="\a\b\f\n\r\t\v"[escape-escapes];
            }
        }
        *output++=value;
    }
    *output='\0';
}

// Convert the file type and rwx text emitted by GNU tar and 7-Zip.
static mode_t archive_mode(const char *text)
{
    mode_t mode=0;
    switch (*text)
    {
        case '-': mode=S_IFREG; break;
        case 'd': mode=S_IFDIR; break;
        case 'l': case 'h': mode=S_IFLNK; break;
        case 'b': mode=S_IFBLK; break;
        case 'c': mode=S_IFCHR; break;
        case 'p': mode=S_IFIFO; break;
        case 's': mode=S_IFSOCK; break;
        default: return 0;
    }
    for (int i=0; i<9 && text[i+1] && text[i+1] != ' '; i++)
        if (strchr("rwxst", text[i+1])) mode|=1<<(8-i);
    return mode;
}

// ZipInfo's decimal time option puts all metadata in eight space-separated fields.
static int zip_listing(Archive *archive, FILE *listing, size_t *capacity, char **line, size_t *buffer, int warning)
{
    while (getline(line, buffer, listing) >= 0)
    {
        const char *fields[8];
        char *name=*line, *separator=NULL;
        if (warning && !strcmp(name, "Empty zipfile.\n")) return 0;
        for (size_t i=0; i<sizeof(fields)/sizeof(*fields); i++)
        {
            fields[i]=name;
            separator=strchr(name, ' ');
            if (!separator) break;
            name=separator+1;
            if (i < 7) name+=strspn(name, " ");
        }
        if (!separator || separator-fields[7] != 15 || fields[7][8] != '.') continue;
        name[strcspn(name, "\n")]='\0';
        const char *stamp=fields[7];
        char date[20];
        snprintf(date, sizeof(date), "%.4s-%.2s-%.2s %.2s:%.2s:%.2s",
            stamp, stamp+4, stamp+6, stamp+9, stamp+11, stamp+13);
        mode_t mode=archive_mode(*line);
        if (*name && name[strlen(name)-1] == '/') mode=S_IFDIR|(mode ? mode&0777 : 0755);
        if (!mode && **line == '?') mode=S_IFREG|0644;
        if (archive_entry(archive, capacity, name, strtoll(fields[3], NULL, 10), archive_time(date), mode) < 0)
            return -1;
    }
    if (warning) { errno=EIO; return -1; }
    return ferror(listing) ? -1 : 0;
}

// Split GNU tar's numeric verbose listing after its mode, owner, size and timestamp.
static int tar_listing(Archive *archive, FILE *listing, size_t *capacity, char **line, size_t *buffer)
{
    while (getline(line, buffer, listing) >= 0)
    {
        char *text=*line, *owner=strchr(text, ' ');
        if (!owner) continue;
        owner+=strspn(owner, " ");
        char *bytes=strchr(owner, ' ');
        if (!bytes) continue;
        bytes+=strspn(bytes, " ");
        char *date;
        off_t size=strtoll(bytes, &date, 10);
        if (date == bytes) continue;
        if (*date == ',') { strtoll(date+1, &date, 10); size=0; }
        if (*date != ' ') continue;
        date+=strspn(date, " ");
        char *clock=strchr(date, ' '), *name=clock ? strchr(clock+1, ' ') : NULL;
        if (!name) continue;
        name++;
        name[strcspn(name, "\n")]='\0';
        mode_t mode=archive_mode(text);
        if (S_ISLNK(mode))
        {
            char *target=strstr(name, text[0] == 'h' ? " link to " : " -> ");
            if (target) *target='\0';
        }
        tar_unescape(name);
        if (archive_entry(archive, capacity, name, size, archive_time(date), mode) < 0)
            return -1;
    }
    return ferror(listing) ? -1 : 0;
}

// Read key/value records after the archive metadata separator in 7-Zip's technical list.
static int seven_listing(Archive *archive, FILE *listing, size_t *capacity, char **line, size_t *buffer)
{
    int members=0, result=0;
    char *name=NULL;
    off_t size=-1;
    time_t mtime=0;
    mode_t mode=0;
    for (;;)
    {
        ssize_t length=getline(line, buffer, listing);
        if (length > 0 && (*line)[length-1] == '\n') (*line)[--length]='\0';
        if (length < 0 || (members && !length))
        {
            if (name) result=archive_entry(archive, capacity, name, size, mtime, mode ? mode : S_IFREG|0644);
            free(name);
            name=NULL;
            size=-1;
            mtime=0;
            mode=0;
            if (result < 0 || length < 0) break;
        }
        else if (!members) members=!strcmp(*line, "----------");
        else if (!strncmp(*line, "Path = ", 7))
        {
            if (name) { result=-1; errno=EIO; break; }
            name=strdup(*line+7);
            if (!name) { result=-1; break; }
        }
        else if (!strncmp(*line, "Size = ", 7) && (*line)[7]) size=strtoll(*line+7, NULL, 10);
        else if (!strncmp(*line, "Modified = ", 11)) mtime=archive_time(*line+11);
        else if (!strcmp(*line, "Folder = +")) mode=S_IFDIR|0755;
        else if (!strncmp(*line, "Attributes = ", 13))
        {
            const char *attributes=*line+13, *unix_mode=strchr(attributes, ' ');
            mode_t parsed=archive_mode(unix_mode ? unix_mode+1 : attributes);
            if (parsed) mode=parsed;
            else if (attributes[0] == 'D') mode=S_IFDIR|0755;
        }
        else if (!strncmp(*line, "Symbolic Link = ", 16) && (*line)[16]) mode=S_IFLNK;
        else if (!strncmp(*line, "Hard Link = ", 12) && (*line)[12]) mode=S_IFLNK;
    }
    free(name);
    return ferror(listing) ? -1 : result;
}

// Free the independently allocated path and member strings.
void archive_free(Archive *archive)
{
    for (size_t i=0; i<archive->count; i++)
    {
        free(archive->entries[i].path);
        free(archive->entries[i].name);
    }
    free(archive->entries);
    free(archive->path);
    *archive=(Archive){0};
}

// Keep directory prefixes contiguous for binary search in the panel.
static int archive_entry_order(const void *left, const void *right)
{
    return strcmp(((const ArchiveEntry *)left)->path, ((const ArchiveEntry *)right)->path);
}

// Check that a cached listing still refers to the same unmodified regular archive.
static int archive_unchanged(const struct stat *old, const struct stat *info)
{
    if (info->st_dev == old->st_dev && info->st_ino == old->st_ino && info->st_size == old->st_size &&
        info->st_mtim.tv_sec == old->st_mtim.tv_sec && info->st_mtim.tv_nsec == old->st_mtim.tv_nsec &&
        info->st_ctim.tv_sec == old->st_ctim.tv_sec && info->st_ctim.tv_nsec == old->st_ctim.tv_nsec) return 0;
    errno=ESTALE;
    return -1;
}

// A packer must read the same open file that was checked against the listing.
static int archive_check_fd(const Archive *archive, int fd)
{
    struct stat info;
    if (fstat(fd, &info) != 0) return -1;
    return archive_unchanged(&archive->info, &info);
}

// Hold the listed archive open while reading or updating its snapshot.
static int archive_source_fd(const Archive *archive, int flags)
{
    int fd=open(archive->path, O_RDONLY|O_NOFOLLOW|O_NONBLOCK|flags);
    if (fd < 0 || archive_check_fd(archive, fd) == 0) return fd;
    int error=errno;
    close(fd);
    errno=error;
    return -1;
}

// List through the available tool and publish a sorted snapshot only on success.
int archive_load(Archive *archive, const char *path)
{
    const ArchiveFormat *format=archive_format_info(path);
    *archive=(Archive){0};
    if (!format) { errno=ENOTSUP; return -1; }
    archive->format=format->kind;
    archive->compressor=format->compressor;
    archive->path=realpath(path, NULL);
    if (!archive->path || stat(archive->path, &archive->info) < 0) goto fail;
    if (!S_ISREG(archive->info.st_mode)) { errno=EINVAL; goto fail; }
    FILE *listing=tmpfile();
    if (!listing) goto fail;
    int kind=archive->format, status=-1, warning=0;
    int fd=fileno(listing);
    if (kind == ARC_TAR || kind == ARC_COMPRESSED_TAR)
        status=archive_command((const char *[]){"tar","-tvf",archive->path,"--numeric-owner","--full-time",
            "--quoting-style=escape","--quote-chars= ",NULL}, NULL, fd);
    else if (kind == ARC_GZIP)
        status=archive_command((const char *[]){"gzip","-lq","--",archive->path,NULL}, NULL, fd);
    else if (kind == ARC_XZ)
        status=archive_command((const char *[]){"xz","--robot","-l","--",archive->path,NULL}, NULL, fd);
    else if (kind == ARC_ZIP)
    {
        status=zip_list(archive->path, fd);
        warning=status < 0 && errno == EAGAIN;
        if (warning) status=0;
        if (status != 0 && errno == ENOENT) archive->format|=ARC_ZIP_SEVEN;
    }
    if (kind == ARC_7Z || kind == ARC_OTHER || (archive->format & ARC_ZIP_SEVEN))
    {
        const char *args[]={NULL,"l","-slt","-spd","-ssc","-sccUTF-8",seven_type(archive),"--",archive->path,NULL};
        int flags=archive->format;
        for (int alternative=0;; alternative=alternative ? ARC_ALT_7ZA : ARC_ALT_7Z)
        {
            archive->format=flags|alternative;
            args[0]=seven_command(archive);
            status=archive_command(args, NULL, fd);
            if (status == 0 || errno != ENOENT || alternative == ARC_ALT_7ZA) break;
        }
    }
    char *line=NULL;
    size_t buffer=0, capacity=0;
    if (status == 0) status=fseek(listing, 0, SEEK_SET);
    if (status == 0)
    {
        if (kind == ARC_TAR || kind == ARC_COMPRESSED_TAR)
            status=tar_listing(archive, listing, &capacity, &line, &buffer);
        else if (kind == ARC_GZIP || kind == ARC_XZ)
        {
            if (getline(&line, &buffer, listing) < 0) { errno=EIO; status=-1; }
            else
            {
                const char *base=strrchr(path, '/');
                base=base ? base+1 : path;
                char *name=strndup(base, (size_t)(strrchr(base, '.')-base));
                if (!name) status=-1;
                else
                {
                    off_t size=-1;
                    if (kind == ARC_GZIP)
                    {
                        char *end;
                        strtoll(line, &end, 10);
                        size=strtoll(end, NULL, 10);
                    }
                    else while (getline(&line, &buffer, listing) >= 0)
                    {
                        if (strncmp(line, "file\t", 5)) continue;
                        char *field=line;
                        for (int i=0; i<4 && field; i++)
                        {
                            field=strchr(field, '\t');
                            if (field) field++;
                        }
                        if (field) size=strtoll(field, NULL, 10);
                        break;
                    }
                    status=archive_entry(archive, &capacity, *name ? name : "data", size, archive->info.st_mtime, S_IFREG|0644);
                    free(name);
                }
            }
        }
        else if (kind == ARC_ZIP && !(archive->format & ARC_ZIP_SEVEN))
            status=zip_listing(archive, listing, &capacity, &line, &buffer, warning);
        else status=seven_listing(archive, listing, &capacity, &line, &buffer);
    }
    int error=errno;
    free(line);
    fclose(listing);
    if (status != 0) { errno=error; goto fail; }
    struct stat current;
    if (stat(archive->path, &current) < 0 || archive_unchanged(&archive->info, &current) < 0) goto fail;
    if (archive->count > 1) qsort(archive->entries, archive->count, sizeof(*archive->entries), archive_entry_order);
    size_t used=0;
    for (size_t i=0; i<archive->count; i++)
    {
        ArchiveEntry *entry=&archive->entries[i], *previous=used ? &archive->entries[used-1] : NULL;
        if (previous && !strcmp(previous->path, entry->path))
        {
            if (!S_ISDIR(previous->mode) || !S_ISDIR(entry->mode)) previous->mode=0;
            archive->format|=ARC_AMBIGUOUS;
            free(entry->path);
            free(entry->name);
        }
        else archive->entries[used++]=*entry;
    }
    archive->count=used;
    return 0;
fail:
    {
        int error=errno;
        archive_free(archive);
        errno=error;
        return -1;
    }
}

// Stream regular members to a destination that Commander opened itself.
int archive_extract(const Archive *archive, const ArchiveEntry *entry, int fd)
{
    if (!S_ISREG(entry->mode)) { errno=ENOTSUP; return -1; }
    int source=archive_source_fd(archive, 0);
    if (source < 0) return -1;
    char input[32];
    snprintf(input, sizeof(input), "/proc/self/fd/%d", source);
    int kind=archive->format & ARC_KIND;
    int single_stream=kind == ARC_GZIP || kind == ARC_XZ;
    off_t before=lseek(fd, 0, SEEK_CUR);
    int status;
    if (single_stream)
        status=archive_wait(archive_start((const char *[]){kind == ARC_GZIP ? "gzip" : "xz","-cd",NULL}, NULL, source, fd), 0);
    else if (kind == ARC_TAR || kind == ARC_COMPRESSED_TAR)
        status=archive_command((const char *[]){"tar","-xOf",input,"--occurrence=1","--no-recursion",
            "--no-wildcards","--no-unquote","--absolute-names","--",entry->name,NULL}, NULL, fd);
    else if (kind == ARC_ZIP && !(archive->format & ARC_ZIP_SEVEN))
    {
        char pattern[CMD_MAX*2];
        status=zip_pattern(pattern, entry->name) < 0 ? -1 :
            archive_command((const char *[]){"unzip","-p",input,pattern,NULL}, NULL, fd);
    }
    else
        status=archive_command((const char *[]){seven_command(archive),"x","-so","-spd","-ssc",
            seven_type(archive),"--",input,entry->name,NULL}, NULL, fd);
    if (!status) status=archive_check_fd(archive, source);
    int error=errno;
    close(source);
    errno=error;
    if (status != 0) return -1;
    if (!single_stream && before >= 0 && entry->size >= 0 && lseek(fd, 0, SEEK_CUR)-before != entry->size)
    { errno=EIO; return -1; }
    return 0;
}

// A compressed TAR needs its compressor for the final write.
int archive_writable(const Archive *archive)
{
    int kind=archive->format & ARC_KIND;
    if (archive->format & ARC_AMBIGUOUS) return 0;
    const char *tool=archive->compressor;
    if (kind == ARC_ZIP && !(archive->format & ARC_ZIP_SEVEN)) tool="zip";
    if (tool)
    {
        char *program=archive_program(tool);
        int available=program != NULL;
        free(program);
        return available;
    }
    return kind == ARC_TAR || kind == ARC_ZIP || kind == ARC_7Z;
}

// Copy a whole stream or exactly one member from a stream of selected members.
static int archive_copy_bytes(int source, int target, off_t remaining)
{
    char buffer[16384];
    while (remaining)
    {
        size_t length=remaining > 0 && remaining < (off_t)sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        ssize_t count=read(source, buffer, length);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return -1;
        if (!count)
        {
            if (remaining < 0) return 0;
            errno=EIO;
            return -1;
        }
        for (ssize_t written=0; written<count;)
        {
            ssize_t bytes=write(target, buffer+written, count-written);
            if (bytes < 0 && errno == EINTR) continue;
            if (bytes <= 0) { if (!bytes) errno=EIO; return -1; }
            written+=bytes;
        }
        if (remaining > 0) remaining-=count;
    }
    return 0;
}

// Keep the original archive order when splitting the packer's concatenated output.
static int archive_output_order(const void *left, const void *right)
{
    size_t a=((const ArchiveOutput *)left)->entry->order, b=((const ArchiveOutput *)right)->entry->order;
    return (a > b)-(a < b);
}

// Allocate an argument vector prefilled with its command and options.
static const char **archive_args(const char *const *prefix, size_t length, size_t extra)
{
    const char **args=calloc(length+extra+1, sizeof(*args));
    if (args) memcpy(args, prefix, length*sizeof(*args));
    return args;
}

// Write one staged file from either the batch stream or a single-member command.
static int archive_extract_output(const Archive *archive, const ArchiveOutput *output, int stream)
{
    const ArchiveEntry *entry=output->entry;
    int fd=open(output->path, O_WRONLY|O_CREAT|O_EXCL, (entry->mode&0777)|S_IRUSR);
    if (fd < 0) return -1;
    int result=stream < 0 ? archive_extract(archive, entry, fd) : archive_copy_bytes(stream, fd, entry->size);
    if (!result && entry->mtime) futimens(fd, (struct timespec[]) {{0, UTIME_OMIT}, {entry->mtime, 0}});
    int error=errno;
    if (close(fd) != 0 && !result) { result=-1; error=errno; }
    errno=error;
    return result;
}

// Stream all selected regular files once while holding the archive open.
static int archive_stream_batch(const Archive *archive, ArchiveOutput *outputs, size_t count, int tar, int zip)
{
    int source=-1;
    char input[32];
    const char *tar_args[]={"tar","-xOf",input,"--occurrence=1","--no-recursion",
        "--no-wildcards","--no-unquote","--absolute-names","--"};
    const char *zip_args[]={"unzip","-p",input};
    const char *seven_args[]={seven_command(archive),"x","-so","-spd","-ssc",seven_type(archive),"--",input};
    size_t start=(tar ? sizeof(tar_args) : (zip ? sizeof(zip_args) : sizeof(seven_args)))/sizeof(*tar_args);
    const char **args=archive_args(tar ? tar_args : (zip ? zip_args : seven_args), start, count);
    if (!args) return -1;
    int result=-1, stream[2];
    source=archive_source_fd(archive, 0);
    if (source < 0) goto done;
    snprintf(input, sizeof(input), "/proc/self/fd/%d", source);
    qsort(outputs, count, sizeof(*outputs), archive_output_order);
    for (size_t i=0; i<count; i++)
    {
        const char *name=outputs[i].entry->name;
        if (outputs[i].entry->size < 0) { errno=EIO; goto done; }
        if (!zip) args[start+i]=name;
        else
        {
            char pattern[CMD_MAX*2];
            if (zip_pattern(pattern, name) != 0 || !(args[start+i]=strdup(pattern))) goto done;
        }
    }
    if (pipe2(stream, O_CLOEXEC) != 0) goto done;
    pid_t child=archive_start(args, NULL, -1, stream[1]);
    close(stream[1]);
    if (child >= 0)
    {
        result=0;
        for (size_t i=0; !result && i<count; i++) result=archive_extract_output(archive, &outputs[i], stream[0]);
        if (!result)
        {
            char extra;
            ssize_t bytes;
            do bytes=read(stream[0], &extra, 1); while (bytes < 0 && errno == EINTR);
            if (bytes != 0) { result=-1; errno=EIO; }
        }
    }
    int error=errno;
    close(stream[0]);
    if (child >= 0 && archive_wait(child, 0) != 0 && !result) { result=-1; error=errno; }
    errno=error;
    if (!result) result=archive_check_fd(archive, source);
done:
    {
        int saved=errno;
        if (source >= 0) close(source);
        if (zip) for (size_t i=0; i<count; i++) free((char *)args[start+i]);
        free(args);
        errno=saved;
        return result;
    }
}

// Keep the single-file path for formats without an ordered multi-member stream.
int archive_extract_batch(const Archive *archive, ArchiveOutput *outputs, size_t count)
{
    int kind=archive->format & ARC_KIND;
    int tar=kind == ARC_TAR || kind == ARC_COMPRESSED_TAR;
    int zip=kind == ARC_ZIP && !(archive->format & ARC_ZIP_SEVEN);
    if (count > 1 && (tar || kind == ARC_ZIP || kind == ARC_7Z))
        return archive_stream_batch(archive, outputs, count, tar, zip);
    for (size_t i=0; i<count; i++)
        if (archive_extract_output(archive, &outputs[i], -1) != 0) return -1;
    return 0;
}

// Delete literal members from the temporary copy before appending replacement data.
static int archive_remove(const Archive *archive, const char *temp, const char *const *add, const char *const *remove)
{
    int kind=archive->format & ARC_KIND;
    const char *tar_args[]={"tar","--delete","-f",temp,"--no-recursion","--no-wildcards",
        "--no-unquote","--absolute-names","--"};
    const char *zip_args[]={"zip","-q","-d","-nw",temp,"--"};
    const char *seven_args[]={seven_command(archive),"d","-spd","-ssc","-sae",seven_type(archive),"--",temp};
    int zip=kind == ARC_ZIP && !(archive->format & ARC_ZIP_SEVEN);
    int tar=kind == ARC_TAR || kind == ARC_COMPRESSED_TAR;
    size_t start=(tar ? sizeof(tar_args) : (zip ? sizeof(zip_args) : sizeof(seven_args)))/sizeof(*tar_args);
    size_t count=start;
    const char **args=archive_args(tar ? tar_args : (zip ? zip_args : seven_args), start, archive->count);
    if (!args) return -1;
    for (size_t i=0; i<archive->count; i++)
    {
        const ArchiveEntry *entry=&archive->entries[i];
        int selected=0;
        for (size_t j=0; remove && remove[j] && !selected; j++) selected=archive_contains(remove[j], entry->path);
        for (size_t j=0; add && add[j] && !selected && S_ISREG(entry->mode); j++)
            selected=!strcmp(entry->path, add[j]);
        if (selected) args[count++]=entry->name;
    }
    int result=count == start ? 0 : archive_command(args, NULL, -1);
    free(args);
    return result;
}

// Append all staged paths with one archiver invocation.
static int archive_add(const Archive *archive, const char *temp, const char *directory, const char *const *add)
{
    if (!add || !*add) return 0;
    int kind=archive->format & ARC_KIND;
    int zip=kind == ARC_ZIP && !(archive->format & ARC_ZIP_SEVEN);
    int tar=kind == ARC_TAR || kind == ARC_COMPRESSED_TAR;
    const char *tar_args[]={"tar","-rf",temp,"--no-unquote","--"};
    const char *zip_args[]={"zip","-q","-nw","-y","-r","-MM",temp,"--"};
    const char *seven_args[]={seven_command(archive),"a","-spd","-ssc","-sae","-sse",
        "-snl",seven_type(archive),"--",temp};
    size_t count=0, start=(tar ? sizeof(tar_args) : (zip ? sizeof(zip_args) : sizeof(seven_args)))/sizeof(*tar_args);
    while (add[count]) count++;
    const char **args=archive_args(tar ? tar_args : (zip ? zip_args : seven_args), start, count);
    if (!args) return -1;
    int result=0;
    for (size_t i=0; i<count; i++)
    {
        if (!zip) args[start+i]=add[i];
        else
        {
            size_t length=strlen(add[i]);
            char *path=malloc(length+3);
            if (!path) { result=-1; break; }
            memcpy(path, "./", 2);
            memcpy(path+2, add[i], length+1);
            args[start+i]=path;
        }
    }
    if (!result) result=archive_command(args, directory, -1);
    if (zip) for (size_t i=0; i<count; i++) free((char *)args[start+i]);
    free(args);
    return result;
}

// Decompress a verified snapshot or compress the updated inner TAR via stdin.
static int archive_filter(const char *program, int source, int target, int unpack)
{
    return archive_wait(archive_start((const char *[]){program,unpack ? "-dc" : "-cf",NULL},
        NULL, source, target), 0);
}

// The original survives any copy, packer, or metadata failure.
static int archive_write_snapshot(const Archive *archive, int source, const char *directory,
    const char *const *add, const char *const *remove, struct stat *installed)
{
    size_t prefix=strrchr(archive->path, '/')-archive->path+1;
    char temp[CMD_MAX];
    if (prefix+sizeof(".mc-archive-XXXXXX.zip") > sizeof(temp)) { errno=ENAMETOOLONG; return -1; }
    memcpy(temp, archive->path, prefix);
    int kind=archive->format & ARC_KIND;
    int zip=kind == ARC_ZIP && !(archive->format & ARC_ZIP_SEVEN);
    strcpy(temp+prefix, zip ? ".mc-archive-XXXXXX.zip" : ".mc-archive-XXXXXX");
    int fd=mkstemps(temp, zip ? 4 : 0);
    if (fd < 0) return -1;
    char stage[CMD_MAX], plain[CMD_MAX];
    const char *work=temp;
    int staged=0, result=-1;
    if (!archive->compressor) result=archive_copy_bytes(source, fd, -1);
    else if (archive_stage(stage) == 0)
    {
        staged=1;
        work=plain;
        if (snprintf(plain, sizeof(plain), "%s/archive.tar", stage) >= CMD_MAX) errno=ENAMETOOLONG;
        else
        {
            int inner=open(plain, O_WRONLY|O_CREAT|O_EXCL, 0600);
            if (inner >= 0)
            {
                result=archive_filter(archive->compressor, source, inner, 1);
                int error=errno;
                if (close(inner) < 0 && !result) { result=-1; error=errno; }
                errno=error;
            }
        }
    }
    if (!result) result=archive_remove(archive, work, add, remove);
    if (!result) result=archive_add(archive, work, directory, add);
    if (!result && archive->compressor)
    {
        int inner=open(work, O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        if (inner < 0) result=-1;
        else
        {
            result=archive_filter(archive->compressor, inner, fd, 0);
            int error=errno;
            close(inner);
            errno=error;
        }
    }
    int error=errno;
    if (close(fd) < 0 && result == 0) result=-1;
    else errno=error;
    error=errno;
    if (staged) archive_discard(stage);
    errno=error;
    if (result == 0)
    {
        struct stat info;
        fd=open(temp, O_RDWR|O_NOFOLLOW);
        if (fd < 0) result=-1;
        else
        {
            if (fstat(fd, &info) < 0) result=-1;
            else if ((info.st_uid != archive->info.st_uid || info.st_gid != archive->info.st_gid) &&
                fchown(fd, archive->info.st_uid, archive->info.st_gid) < 0) result=-1;
            if (result == 0 && (fchmod(fd, archive->info.st_mode & 07777) < 0 || fsync(fd) < 0)) result=-1;
            if (result == 0 && (lstat(archive->path, &info) < 0 || archive_unchanged(&archive->info, &info) < 0 ||
                rename(temp, archive->path) < 0)) result=-1;
            if (result == 0 && installed && fstat(fd, installed) != 0) *installed=(struct stat){0};
            int error=errno;
            close(fd);
            errno=error;
        }
    }
    if (result < 0)
    {
        int error=errno;
        unlink(temp);
        errno=error;
    }
    return result;
}

// Serialize Commander writes on the original inode and reject stale selections.
int archive_update(Archive *archive, const char *directory, const char *const *add,
    const char *const *remove, const char *reload_path)
{
    if (!archive_writable(archive)) { errno=ENOTSUP; return -1; }
    int source=archive_source_fd(archive, O_CLOEXEC);
    if (source < 0) return -1;
    struct stat info, installed={0};
    int result=-1;
    if (flock(source, LOCK_EX|LOCK_NB) == 0 && lstat(archive->path, &info) == 0 &&
        archive_unchanged(&archive->info, &info) == 0)
        result=archive_write_snapshot(archive, source, directory, add, remove, reload_path ? &installed : NULL);
    int error=errno;
    close(source);
    // Another writer or a redirected symlink must not change the editor's snapshot.
    if (!result && reload_path && installed.st_ino)
    {
        Archive updated;
        if (archive_load(&updated, reload_path) == 0)
        {
            if (!strcmp(updated.path, archive->path) && archive_unchanged(&installed, &updated.info) == 0)
            {
                archive_free(archive);
                *archive=updated;
            }
            else archive_free(&updated);
        }
    }
    errno=error;
    return result;
}
