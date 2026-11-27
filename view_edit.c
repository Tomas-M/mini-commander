#include "includes.h"
#include "types.h"
#include "globals.h"
#include <sys/file.h>

static const char tab_marker[]="<--->";
static const char default_block_path[]="~/.local/share/mc/mcedit/mcedit.clip";
static const off_t editor_limit=(off_t)4*1024*1024*1024;

typedef struct {
    int row, byte, top, left;
    off_t mark_start, mark_end;
    size_t revision;
} editor_state;

typedef struct undo_entry {
    struct undo_entry *next;
    editor_state state;
    off_t start;
    size_t removed, inserted;
    char text[];
} undo_entry;

static void copy_text_range(file_lines *lines, off_t start, off_t end, char *text);

// Movement costs only a state record; edits additionally retain the replaced bytes.
static undo_entry *remember_edit(file_lines *lines, editor_state state, off_t start, off_t end, size_t inserted)
{
    if ((uintmax_t)(end-start) > SIZE_MAX-sizeof(undo_entry)) { errno=ENOMEM; return NULL; }
    size_t removed=end-start;
    undo_entry *entry=malloc(sizeof(*entry)+removed);
    if (!entry) return NULL;
    *entry=(undo_entry){.state=state, .start=start, .removed=removed, .inserted=inserted};
    if (removed) copy_text_range(lines, start, end, entry->text);
    return entry;
}

// Complete partial writes and retry interrupted writes before reporting a failure.
static int write_all(int fd, const char *data, size_t length)
{
    while (length)
    {
        ssize_t written=write(fd, data, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0)
        {
            if (written == 0) errno=EIO;
            return -1;
        }
        data+=written;
        length-=written;
    }
    return 0;
}

// Release a complete list or a partially constructed edit.
void free_file_lines(file_lines *head) {
    while (head) {
        file_lines *next=head->next;
        free(head->line);
        free(head);
        head=next;
    }
}

// Split exact bytes into terminated lines, preserving empty lines and embedded NULs.
static file_lines *split_file_lines(const char *data, size_t length, off_t *count, file_lines **tail)
{
    file_lines *head=NULL;
    *tail=NULL;
    *count=0;
    for (size_t offset=0;;)
    {
        const char *newline=memchr(data+offset, '\n', length-offset);
        size_t bytes=newline ? (size_t)(newline-data)-offset : length-offset;
        if (bytes > INT_MAX) { errno=EFBIG; break; }
        file_lines *next=malloc(sizeof(*next));
        if (!next) break;
        next->line=malloc(bytes+1);
        if (!next->line) { free(next); break; }
        memcpy(next->line, data+offset, bytes);
        next->line[bytes]='\0';
        next->line_length=bytes;
        next->next=NULL;
        if (*tail) (*tail)->next=next;
        else head=next;
        *tail=next;
        (*count)++;
        if (!newline) return head;
        offset+=bytes+1;
    }
    free_file_lines(head);
    return NULL;
}

// Check the opened file before mapping it, so both UI entry points and symlinks
// use its actual size and never narrow a 64-bit file size to size_t silently.
static file_lines *load_file_lines(const char *filename, off_t *num_lines, off_t *num_bytes, int editor_mode)
{
    *num_lines=0;
    *num_bytes=0;
    int fd=open(filename, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat statbuf;
    if (fstat(fd, &statbuf) != 0) { close(fd); return NULL; }
    *num_bytes=statbuf.st_size;
    const off_t warning_size=(off_t)64*1024*1024;
    if (statbuf.st_size < 0 || (uintmax_t)statbuf.st_size > SIZE_MAX ||
        (editor_mode && statbuf.st_size > editor_limit))
    {
        close(fd);
        errno=EFBIG;
        return NULL;
    }
    if (editor_mode && statbuf.st_size > warning_size &&
        show_dialog("Large file: editing may be slow.\nOpen anyway?",
            (char *[]) {"Open", "Cancel", NULL}, 1, NULL, 0, 0, 0) != 1)
    {
        close(fd);
        errno=ECANCELED;
        return NULL;
    }
    size_t length=(size_t)statbuf.st_size;
    char *data=length ? mmap(NULL, length, PROT_READ, MAP_PRIVATE, fd, 0) : "";
    if (data == MAP_FAILED) { close(fd); return NULL; }
    file_lines *tail, *head=split_file_lines(data, length, num_lines, &tail);
    int error=errno;
    if (length) munmap(data, length);
    close(fd);
    errno=error;
    return head;
}

file_lines *read_file_lines(const char *filename, off_t *num_lines, off_t *num_bytes)
{
    return load_file_lines(filename, num_lines, num_bytes, 0);
}

// Resolve a row and, when requested, its absolute byte offset.
static file_lines *line_at_row(file_lines *line, int row, off_t *position)
{
    if (position) *position=0;
    for (int i=0; i < row; i++, line=line->next)
        if (position) *position+=line->line_length+1;
    return line;
}

// Resolve a file byte position, treating each line separator as one byte.
static file_lines *line_at_position(file_lines *line, off_t *position, int *row)
{
    if (row) *row=0;
    while (line->next && *position > line->line_length)
    {
        *position-=line->line_length+1;
        line=line->next;
        if (row) (*row)++;
    }
    return line;
}

// Save exact bytes atomically, preserving the metadata and symlinks of existing files.
static int write_file_range(const char *filename, file_lines *lines, off_t start, off_t length, int allow_create)
{
    char *target=realpath(filename, NULL);
    int existing=target != NULL, error=0;
    struct stat original;
    if (existing)
    {
        if (stat(target, &original) != 0) error=errno;
        else if (!S_ISREG(original.st_mode)) error=EINVAL;
    }
    else
    {
        if (!allow_create || errno != ENOENT) return -1;
        target=strdup(filename);
        if (!target) return -1;
    }

    const char *slash=strrchr(target, '/');
    size_t prefix=slash ? slash-target+1 : 0;
    char temp[prefix+sizeof(".mc-edit-XXXXXX")];
    snprintf(temp, sizeof(temp), "%.*s.mc-edit-XXXXXX", (int)prefix, target);
    int fd=error ? -1 : mkstemp(temp);
    if (fd < 0 && !error) error=errno;
    if (!error)
    {
        file_lines *line=line_at_position(lines, &start, NULL);
        for (; length; line=line->next)
        {
            int bytes=line->line_length-start;
            if (bytes > length) bytes=length;
            if (write_all(fd, line->line+start, bytes) != 0) { error=errno; break; }
            length-=bytes;
            if (!length) break;
            if (write_all(fd, "\n", 1) != 0) { error=errno; break; }
            length--;
            start=0;
        }
        // Apply the mode after ownership and data changes, which can clear special mode bits.
        if (!error && existing && fchown(fd, original.st_uid, original.st_gid) != 0) error=errno;
        if (!error && existing && fchmod(fd, original.st_mode & 07777) != 0) error=errno;
        if (!error && fsync(fd) != 0) error=errno;
        if (close(fd) != 0 && !error) error=errno;
        if (!error && (existing ? rename(temp, target) : rename_no_replace(temp, target)) != 0) error=errno;
        if (error) unlink(temp);
    }
    free(target);
    if (!error) return 0;
    errno=error;
    return -1;
}

// Copy a half-open byte range, including embedded NULs and line separators.
static void copy_text_range(file_lines *lines, off_t start, off_t end, char *text)
{
    off_t length=end-start;
    file_lines *line=line_at_position(lines, &start, NULL);
    while (length)
    {
        int bytes=line->line_length-start;
        if (bytes > length) bytes=length;
        memcpy(text, line->line+start, bytes);
        text+=bytes;
        length-=bytes;
        if (!length) break;
        *text++='\n';
        length--;
        line=line->next;
        start=0;
    }
}

// Build replacement lines before changing the file, so allocation failure loses no data.
static int replace_text_range(file_lines *lines, off_t start, off_t end, const char *text, size_t length, off_t *num_lines)
{
    file_lines *first=line_at_position(lines, &start, NULL);
    file_lines *last=line_at_position(lines, &end, NULL);
    size_t retained=start+last->line_length-end;
    if (length >= SIZE_MAX-retained) { errno=EFBIG; return -1; }
    size_t total=retained+length;
    char *data=malloc(total+1);
    if (!data) return -1;
    memcpy(data, first->line, start);
    if (length) memcpy(data+start, text, length);
    memcpy(data+start+length, last->line+end, last->line_length-end);

    file_lines *tail;
    off_t added;
    file_lines *head=split_file_lines(data, total, &added, &tail);
    if (!head) { free(data); return -1; }
    file_lines *after=last->next, *old=first->next;
    free(first->line);
    (*num_lines)--;
    while (old != after)
    {
        file_lines *next=old->next;
        free(old->line);
        free(old);
        old=next;
        (*num_lines)--;
    }
    tail->next=after;
    *first=*head;
    free(head);
    free(data);
    *num_lines+=added;
    return 0;
}

// Keep a mark attached to its original text when surrounding bytes are edited.
static off_t move_mark(off_t mark, off_t start, off_t end, size_t length, int right_affinity)
{
    if (mark < start) return mark;
    if (mark > end) return mark+length-(end-start);
    return start+(right_affinity ? length : 0);
}

// Match the Unicode word boundary used by the former keyword expressions.
static int highlight_word(const char *text)
{
    wchar_t ch;
    mbstate_t state={0};
    size_t bytes=mbrtowc(&ch, text, strnlen(text, MB_CUR_MAX), &state);
    return bytes > 0 && bytes <= MB_CUR_MAX && (ch == L'_' || iswalnum(ch));
}

// Find a fixed keyword, rejecting suffixes such as "integer" or "int中文".
static int highlight_keyword(const char *text, const char *words)
{
    while (*words)
    {
        int length=strcspn(words, " ");
        if (!strncmp(text, words, length) && !highlight_word(text+length)) return length;
        words+=length;
        if (*words) words++;
    }
    return 0;
}

// Recognize the existing C/shell rules in priority order, including greedy spans.
static int highlight_token(const char *text, int syntax, int *attributes)
{
    int length=0, color=COLOR_WHITE_ON_BLUE, bold=0;
    const char *end;
    if (*text && (syntax & SYNTAX_C))
    {
        if (*text == '"' && (end=strrchr(text+1, '"')))
            { length=end-text+1; color=COLOR_GREEN_ON_BLUE; }
        else if (!strncmp(text, "#include", 8) || !strncmp(text, "#define", 7))
            { length=strlen(text); color=COLOR_RED_ON_BLUE; bold=A_BOLD; }
        else if (!strncmp(text, "//", 2))
            { length=strlen(text); color=COLOR_YELLOW_ON_BLUE; }
        // The former musl expression also accepts buffer ends as word boundaries.
        else if (!strncmp(text, "...", 3) && (!text[3] || highlight_word(text+3)))
            { length=3; color=COLOR_YELLOW_ON_BLUE; bold=A_BOLD; }
        else if ((length=highlight_keyword(text, "auto break case char const continue default do double else enum extern float for goto if int long register return short signed sizeof static struct switch typedef union unsigned void volatile while asm inline wchar_t")))
            { color=COLOR_YELLOW_ON_BLUE; bold=A_BOLD; }
        else if (strchr("!%=*+-></", *text) || !strncmp(text, "&&", 2) || !strncmp(text, "||", 2))
        {
            length=1; color=COLOR_YELLOW_ON_BLUE; bold=A_BOLD;
            const char *pairs="==!=&&->||";
            for (int i=0; pairs[i]; i+=2)
                if (text[0] == pairs[i] && text[1] == pairs[i+1]) length=2;
        }
        else if (strchr("(){},:?[]", *text))
            { length=1; color=COLOR_CYAN_ON_BLUE; }
        else if (strchr(";&^~|", *text))
            { length=1; color=COLOR_MAGENTA_ON_BLUE; bold=A_BOLD; }
    }
    if (*text && !length && (syntax & SYNTAX_SHELL))
    {
        if (!strncmp(text, "#!/", 3))
            { length=strlen(text); color=COLOR_CYAN_ON_BLACK; }
        else if (*text == '#')
            { length=strlen(text); color=COLOR_YELLOW_ON_BLUE; }
        else if (strchr(";{}", *text))
            { length=1; color=COLOR_CYAN_ON_BLUE; bold=A_BOLD; }
        else if (*text == '$')
        {
            length=1; color=COLOR_GREEN_ON_BLUE; bold=A_BOLD;
            if ((text[1] == '(' || text[1] == '{') && (end=strrchr(text+2, text[1] == '(' ? ')' : '}')))
                { length=end-text+1; bold=0; }
            else if (text[1] && strchr("*@#?-$_!0123456789", text[1]))
                { length=2; color=COLOR_RED_ON_BLUE; }
            else length+=strspn(text+1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
        }
        else if ((text[0] == '1' || text[0] == '2') && text[1] == '>')
        {
            length=2; color=COLOR_RED_ON_BLUE; bold=A_BOLD;
            if (text[2] == '&' && text[3] == (text[0] == '1' ? '2' : '1')) length=4;
        }
        else
        {
            if (!strncmp(text, "function", 8) && !highlight_word(text+8))
                for (const char *next=text+8; (next=strstr(next, "()")); next+=2) length=next-text+2;
            int name=strspn(text, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
            if (!length && name && !strncmp(text+name, "()", 2)) length=name+2;
            if (length) { color=COLOR_MAGENTA_ON_BLUE; bold=A_BOLD; }
            else if ((length=highlight_keyword(text, "break case clear continue declare done do echo elif else esac exit export fi for getopts if in read return select set shift source then trap until unset wait while")))
                { color=COLOR_YELLOW_ON_BLUE; bold=A_BOLD; }
        }
    }
    *attributes=COLOR_PAIR(color)|bold;
    return length;
}

// Render complete UTF-8 cells and clip by columns without wrapping into the next row.
void display_line(WINDOW *win, file_lines *line, int max_x, int current_col, int editor_mode, int show_tabs, int syntax, off_t mark_start, off_t mark_end)
{
    int row=getcury(win), column=0, match_end=0, attributes=COLOR_PAIR(COLOR_WHITE_ON_BLUE);
    int tab_width=sizeof(tab_marker)-1;
    const char *text=line->line;
    int trailing_start=line->line_length;
    if (show_tabs)
        while (trailing_start > 0 && text[trailing_start-1] == ' ') trailing_start--;
    for (int offset=0; offset < line->line_length && column < current_col+max_x;)
    {
        wchar_t chars[CCHARW_MAX];
        int width, bytes=text_cell(text+offset, line->line_length-offset, chars, &width);
        int is_tab=chars[0] == L'\t';
        if (is_tab) width=tab_width;
        if (offset >= match_end)
            match_end=offset+highlight_token(text+offset, syntax, &attributes);
        int cell_attributes=attributes;
        if (is_tab)
        {
            if (show_tabs) cell_attributes=COLOR_PAIR(COLOR_CYAN_ON_BLUE);
        }
        else if (show_tabs && offset >= trailing_start)
        {
            cell_attributes=COLOR_PAIR(COLOR_CYAN_ON_BLUE);
            chars[0]=L'.';
        }
        else if (!iswprint(chars[0]))
        {
            chars[0]=editor_mode && chars[0] < 32 ? L'@'+chars[0] : L'.';
            if (editor_mode) cell_attributes=COLOR_PAIR(COLOR_WHITE_ON_RED);
        }
        if (offset < mark_end && offset+bytes > mark_start)
            cell_attributes=COLOR_PAIR(COLOR_BLACK_ON_CYAN);
        // Clip each marker column while keeping the tab a single editable byte.
        for (int part=0; part < (is_tab ? tab_width : 1); part++)
        {
            int x=column+part-current_col, cell_width=is_tab ? 1 : width;
            if (x < 0 || x+cell_width > max_x) continue;
            if (is_tab) chars[0]=show_tabs ? tab_marker[part] : L' ';
            cchar_t cell;
            setcchar(&cell, chars, cell_attributes & ~A_COLOR, PAIR_NUMBER(cell_attributes), NULL);
            mvwadd_wchnstr(win, row, x, &cell, 1);
        }
        column+=width;
        offset+=bytes;
    }
}


// Compare decoded characters so case-insensitive search also works with non-ASCII text.
static int text_matches(const char *text, int length, const char *pattern)
{
    int remaining=strlen(pattern);
    while (remaining)
    {
        wchar_t left, right;
        mbstate_t left_state={0}, right_state={0};
        size_t left_bytes=mbrtowc(&left, text, length, &left_state);
        size_t right_bytes=mbrtowc(&right, pattern, remaining, &right_state);
        if (!left_bytes || left_bytes > (size_t)length || right_bytes > (size_t)remaining) return 0;
        if (towlower(left) != towlower(right)) return 0;
        text+=left_bytes;
        length-=left_bytes;
        pattern+=right_bytes;
        remaining-=right_bytes;
    }
    return 1;
}

// A virtual file is saved only when its external writeback also succeeds.
static int save_editor_file(const char *filename, file_lines *lines, off_t length, const EditorTarget *target)
{
    if (write_file_range(filename, lines, 0, length, 0) != 0) return -1;
    return target && target->commit ? target->commit(target->data, filename) : 0;
}

// Expand the clipboard shortcut and keep paths in an archive relative to its disk directory.
static int resolve_block_path(const char *name, char *path)
{
    int length;
    if (name[0] == '~' && name[1] == '/')
    {
        const char *home=getenv("HOME");
        if ((!home || !*home) && pw) home=pw->pw_dir;
        if (!home || home[0] != '/') { errno=ENOENT; return -1; }
        length=snprintf(path, CMD_MAX, "%s%s", home, name+1);
    }
    else if (name[0] != '/' && active_panel->archive_root)
    {
        const char *directory=active_panel->path;
        const char *slash=memrchr(directory, '/', active_panel->archive_root);
        length=snprintf(path, CMD_MAX, "%.*s/%s", (int)(slash-directory), directory, name);
    }
    else { strcpy(path, name); return 0; }
    if (length >= 0 && length < CMD_MAX) return 0;
    errno=ENAMETOOLONG;
    return -1;
}

// Read the whole insertion before modifying the editor or its undo history.
static char *read_insert_file(const char *path, off_t document_size, size_t *length)
{
    int fd=open(path, O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat info;
    int error=0;
    if (fstat(fd, &info) != 0) error=errno;
    else if (!S_ISREG(info.st_mode)) error=EINVAL;
    else if (info.st_size < 0 || info.st_size > editor_limit-document_size ||
        (uintmax_t)(document_size+info.st_size) > SIZE_MAX) error=EFBIG;
    size_t size=error ? 0 : info.st_size;
    char *data=error ? NULL : malloc(size ? size : 1);
    if (!data && !error) error=errno;
    for (size_t offset=0; !error && offset < size;)
    {
        size_t remaining=size-offset;
        ssize_t count=read(fd, data+offset, remaining > SSIZE_MAX ? SSIZE_MAX : remaining);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { error=count < 0 ? errno : EIO; break; }
        offset+=count;
    }
    if (close(fd) != 0 && !error) error=errno;
    if (error) { free(data); errno=error; return NULL; }
    *length=size;
    return data;
}

// Keep each path on one line, including names with literal backslashes or line breaks.
static char *filepos_key(const char *path)
{
    while (path[0] == '/' && path[1] == '/') path++;
    char *key=malloc(2*strlen(path)+1);
    if (!key) return NULL;
    char *out=key;
    for (; *path; path++)
        switch (*path)
        {
            case '\\': *out++='\\'; *out++='\\'; break;
            case '\n': *out++='\\'; *out++='n'; break;
            case '\r': *out++='\\'; *out++='r'; break;
            default: *out++=*path; break;
        }
    *out='\0';
    return key;
}

// The last space separates the path from its coordinates.
static const char *filepos_fields(const char *record, const char *key)
{
    const char *space=strrchr(record, ' ');
    if (!space || (size_t)(space-record) != strlen(key) || memcmp(record, key, space-record)) return NULL;
    return space+1;
}

// Read decimal coordinates without narrowing or accepting partial numbers.
static const char *filepos_values(const char *fields, long long values[3])
{
    for (int i=0; i<3; i++)
    {
        if (*fields < '0' || *fields > '9') return NULL;
        char *end;
        errno=0;
        values[i]=strtoll(fields, &end, 10);
        if (errno == ERANGE) return NULL;
        if (i == 2) return strchr(";\r\n", *end) ? end : NULL;
        if (*end != ';') return NULL;
        fields=end+1;
    }
    return NULL;
}

// A history file must be a regular file so opening the editor cannot block on a pipe.
static FILE *open_filepos(const char *path)
{
    int fd=open(path, O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat info;
    FILE *file=NULL;
    if (fstat(fd, &info) == 0)
    {
        if (S_ISREG(info.st_mode)) file=fdopen(fd, "r");
        else errno=EINVAL;
    }
    if (file) return file;
    int error=errno;
    close(fd);
    errno=error;
    return NULL;
}

// Prefer the exact byte offset when it still identifies a character on the saved line.
static void load_file_position(const char *path, const char *key, file_lines *lines, off_t count,
    int tab_width, int *row, int *byte)
{
    FILE *file=open_filepos(path);
    if (!file) return;
    char *record=NULL;
    size_t capacity=0;
    while (getline(&record, &capacity, file) >= 0)
    {
        const char *fields=filepos_fields(record, key);
        long long values[3];
        if (!fields || !filepos_values(fields, values) || values[0] == 0) continue;
        off_t line_number=values[0] < count ? values[0] : count;
        *row=line_number > INT_MAX ? INT_MAX-1 : (int)line_number-1;
        off_t start;
        file_lines *line=line_at_row(lines, *row, &start);
        int column=values[1] > INT_MAX ? INT_MAX : (int)values[1];
        *byte=text_offset(line->line, line->line_length, column, tab_width);
        long long offset=values[2]-start;
        int saved_line_exists=values[0] == (long long)*row+1;
        int offset_in_line=offset >= 0 && offset <= line->line_length;
        if (saved_line_exists && offset_in_line && offset != *byte)
        {
            int next=0;
            while (next < offset) next=text_next(line->line, line->line_length, next);
            if (next == offset) *byte=next;
        }
        break;
    }
    free(record);
    fclose(file);
}

// Replace this path's record and preserve other paths and existing bookmark fields.
static int update_filepos(FILE *old, FILE *file, const char *key, int line, int column, off_t position)
{
    char *record=NULL;
    size_t capacity=0;
    ssize_t length;
    int found=0, newline=1, ok=1;
    while (ok && old && (length=getline(&record, &capacity, old)) >= 0)
    {
        const char *fields=filepos_fields(record, key);
        if (fields)
        {
            if (found) continue;
            found=1;
            const char *suffix=filepos_values(fields, (long long[3]){0});
            if (!suffix || *suffix != ';') suffix="";
            ok=fprintf(file, "%s %d;%d;%lld%.*s\n", key, line, column, (long long)position,
                (int)strcspn(suffix, "\r\n"), suffix) >= 0;
            newline=1;
        }
        else
        {
            ok=fwrite(record, 1, length, file) == (size_t)length;
            newline=record[length-1] == '\n';
        }
    }
    if (old && (!feof(old) || ferror(old))) ok=0;
    if (ok && !found)
        ok=fprintf(file, "%s%s %d;%d;%lld\n", newline ? "" : "\n", key, line, column, (long long)position) >= 0;
    free(record);
    return ok;
}

// Serialize updates on the directory and publish a complete replacement with rename.
static void save_file_position(char *path, const char *key, int line, int column, off_t position)
{
    char *slash=strrchr(path, '/');
    *slash='\0';
    mkdir_recursive(path, 0700);
    int directory=open(path, O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    *slash='/';
    if (directory < 0) return;
    if (flock(directory, LOCK_EX) == 0)
    {
        FILE *old=open_filepos(path);
        if (old || errno == ENOENT)
        {
            char temp[strlen(path)+sizeof(".XXXXXX")];
            snprintf(temp, sizeof(temp), "%s.XXXXXX", path);
            int fd=mkstemp(temp);
            if (fd >= 0)
            {
                FILE *file=fdopen(fd, "w");
                if (file)
                {
                    int ok=update_filepos(old, file, key, line, column, position);
                    if (fclose(file) == 0 && ok) rename(temp, path);
                }
                else close(fd);
                unlink(temp);
            }
        }
        if (old) fclose(old);
    }
    close(directory);
}

int view_edit_file(const char *filename, int editor_mode, const EditorTarget *target) {
    const char *label=target ? target->label : filename;
    int max_y, max_x;
    int screen_start_line = 0;
    int screen_start_col = 0;
    int cursor_row = 0;
    int is_modified = 0;
    int show_tabs=editor_mode;
    int syntax=0;
    int tab_width=sizeof(tab_marker)-1;
    off_t mark_start=-1, mark_end=-1;
    off_t drag_start=-1;
    mmask_t saved_mousemask=0;
    int saved_mouseinterval=0, pressed_button=0;
    char find_str[CMD_MAX] = {0};
    char block_path[CMD_MAX];
    strcpy(block_path, default_block_path);
    const char *editor_buttons[]={"Save", "Mark", "", "Copy", "Move", "Search", "Delete", "HideTabs", "Quit"};
    const char *viewer_buttons[]={"", "Quit", "", "", "", "Search", "", "", "Quit"};
    const char **buttons=editor_mode ? editor_buttons : viewer_buttons;

    // Ask about large files before loading their contents or opening editor windows.
    off_t num_lines, num_bytes;
    file_lines *lines=load_file_lines(filename, &num_lines, &num_bytes, editor_mode);
    if (!lines)
    {
        if (errno == ECANCELED) return 0;
        if (errno == EFBIG)
            show_errormsg(editor_mode ? "File is too large to open safely.\nEditor limit: 4 GiB." :
                "File is too large to open safely.");
        else show_errormsg(SPRINTF("Cannot open file:\n%s\n%s", label, strerror(errno)));
        return -1;
    }

    // Get the screen dimensions
    getmaxyx(stdscr, max_y, max_x);

    // Top line on screen
    WINDOW *toprow_win = newwin(1, max_x, 0, 0);
    wbkgd(toprow_win, COLOR_PAIR(COLOR_BLACK_ON_CYAN));
    wattron(toprow_win, COLOR_PAIR(COLOR_BLACK_ON_CYAN));

    // Create a new window for displaying the file content
    WINDOW *content_win = newwin(max_y - 2, max_x, 1, 0);
    if (!toprow_win || !content_win)
    {
        delwin(toprow_win);
        delwin(content_win);
        free_file_lines(lines);
        show_errormsg("Terminal is too small to open the file.");
        return -1;
    }
    keypad(content_win, TRUE);

    werase(content_win); // Clear the window
    wbkgd(content_win, COLOR_PAIR(COLOR_WHITE_ON_BLUE)); // Set the background color
    wattron(content_win, COLOR_PAIR(COLOR_WHITE_ON_BLUE));

    // Extract file extension
    const char *file_type = strrchr(filename, '.');  // find last '.' in filename

    int cursor_byte=0;
    char position_file[CMD_MAX], *position_key=NULL;
    if (editor_mode)
    {
        const char *home=getenv("HOME");
        if (home && home[0] == '/' && (size_t)snprintf(position_file, sizeof(position_file),
            "%s/.local/share/mc/filepos", home) < sizeof(position_file))
            position_key=filepos_key(label);
        if (position_key)
            load_file_position(position_file, position_key, lines, num_lines, tab_width, &cursor_row, &cursor_byte);
        if (file_type && (!strcmp(file_type, ".c") || !strcmp(file_type, ".h"))) syntax|=SYNTAX_C;
        if ((file_type && !strcmp(file_type, ".sh")) || (lines->line_length > 3 && !strncmp(lines->line, "#!/", 3))) syntax|=SYNTAX_SHELL;
        // Receive press, drag and release separately; restore panel mouse behavior on exit.
        mousemask(BUTTON1_PRESSED|BUTTON1_RELEASED|BUTTON1_CLICKED|REPORT_MOUSE_POSITION, &saved_mousemask);
        saved_mouseinterval=mouseinterval(0);
        mouse_tracking(1);
    }

    // Byte positions identify edits; terminal columns are derived only for display/navigation.
    int input=ERR;
    undo_entry *undo=NULL;
    size_t revision=0, next_revision=0, saved_revision=0;
    while (1)
    {
        off_t seek;
        file_lines *current_line=line_at_row(lines, cursor_row, &seek);
        int column=text_column(current_line->line, cursor_byte, tab_width);
        // Insertions and line joins can attach existing combining marks to the preceding character.
        cursor_byte=text_offset(current_line->line, current_line->line_length, column, tab_width);
        off_t position=seek+cursor_byte, selected_start=mark_start;
        off_t selected_end=mark_end >= 0 ? mark_end : position;
        if (selected_start >= 0 && selected_start > selected_end)
        {
            off_t swap=selected_start;
            selected_start=selected_end;
            selected_end=swap;
        }
        if (mark_start < 0) selected_end=-1;
        if (editor_mode && input != KEY_MOUSE && input != 21)
        {
            if (cursor_row < screen_start_line) screen_start_line=cursor_row;
            if (cursor_row >= screen_start_line+max_y-2) screen_start_line=cursor_row-max_y+3;
            if (column < screen_start_col) screen_start_col=column;
            wchar_t chars[CCHARW_MAX];
            int cursor_width=1;
            if (cursor_byte < current_line->line_length)
            {
                text_cell(current_line->line+cursor_byte, current_line->line_length-cursor_byte, chars, &cursor_width);
                if (chars[0] == L'\t') cursor_width=tab_width;
                if (cursor_width > max_x) cursor_width=max_x;
            }
            if (column+cursor_width > screen_start_col+max_x) screen_start_col=column+cursor_width-max_x;
        }

        draw_buttons(max_y, max_x, buttons);
        wnoutrefresh(stdscr);
        werase(content_win);
        off_t shown_position;
        file_lines *shown=line_at_row(lines, screen_start_line, &shown_position);
        int shown_rows=0;
        for (; shown && shown_rows < max_y-2; shown_rows++, shown=shown->next)
        {
            wmove(content_win, shown_rows, 0);
            display_line(content_win, shown, max_x, screen_start_col, editor_mode, show_tabs, syntax, selected_start-shown_position, selected_end-shown_position);
            shown_position+=shown->line_length+1;
        }
        werase(toprow_win);
        if (editor_mode)
        {
            char charcode[16];
            if (cursor_byte < current_line->line_length)
            {
                wchar_t chars[CCHARW_MAX];
                int width;
                text_cell(current_line->line+cursor_byte, current_line->line_length-cursor_byte, chars, &width);
                snprintf(charcode, sizeof(charcode), "U+%04X", (unsigned int)chars[0]);
            }
            else snprintf(charcode, sizeof(charcode), "%s", current_line->next ? "#10" : "<EOF>");
            mvwprintw(toprow_win, 0, 0, "%s   [%c%s--] %3d L:[%3d+%3d %3d/%3lld] *(%4lld/%lldb)   %s",
                label, mark_start >= 0 ? 'B' : '-', is_modified ? "M" : "-", column, screen_start_line+1, cursor_row-screen_start_line,
                cursor_row+1, (long long)num_lines, (long long)(seek+cursor_byte), (long long)num_bytes, charcode);
        }
        else
        {
            int last=screen_start_line+shown_rows;
            mvwprintw(toprow_win, 0, 0, "%s", label);
            int width=snprintf(NULL, 0, "        %d/%lld   %lld%%", last, (long long)num_lines, (long long)(100*last/num_lines));
            mvwprintw(toprow_win, 0, max_x-width, "        %d/%lld   %lld%%", last, (long long)num_lines, (long long)(100*last/num_lines));
        }
        wnoutrefresh(toprow_win);
        if (editor_mode)
        {
            // A click can snap to the start of a character clipped by the viewport.
            int x=column-screen_start_col;
            if (x < 0) x=0;
            if (x >= max_x) x=max_x-1;
            wmove(content_win, cursor_row-screen_start_line, x);
        }
        wnoutrefresh(content_win);
        refresh_screen(editor_mode);

        char input_text[MB_LEN_MAX+1];
        MEVENT event;
        input=read_text_key(content_win, input_text, &event);
        if (input == KEY_MOUSE)
        {
            int key=button_key(&event, buttons, &pressed_button);
            if (drag_start < 0) input=key;
        }
        else pressed_button=0;
        editor_state before={cursor_row, cursor_byte, screen_start_line, screen_start_col, mark_start, mark_end, revision};
        if (input == 21 && editor_mode) // Ctrl+U also restores movement and viewport changes.
        {
            if (!undo) continue;
            if ((undo->removed || undo->inserted) &&
                replace_text_range(lines, undo->start, undo->start+undo->inserted, undo->text, undo->removed, &num_lines) != 0)
            { show_errormsg(SPRINTF("Cannot undo:\n%s", strerror(errno))); continue; }
            num_bytes+=(off_t)undo->removed-(off_t)undo->inserted;
            cursor_row=undo->state.row;
            cursor_byte=undo->state.byte;
            screen_start_line=undo->state.top;
            screen_start_col=undo->state.left;
            mark_start=undo->state.mark_start;
            mark_end=undo->state.mark_end;
            revision=undo->state.revision;
            is_modified=revision != saved_revision;
            undo_entry *previous=undo->next;
            free(undo);
            undo=previous;
            drag_start=-1;
            continue;
        }
        if (input != KEY_MOUSE) drag_start=-1;
        int target_column=-1;
        off_t edit_start=position, edit_end=position;
        size_t insert_length=0;
        const char *insert=NULL;
        char *block=NULL;
        switch (input)
        {
            case KEY_F(9):
                if (editor_mode)
                {
                    show_tabs=!show_tabs;
                    editor_buttons[7]=show_tabs ? "HideTabs" : "ShowTabs";
                }
                break;
            case KEY_F(3):
                if (!editor_mode) goto close_editor;
                if (mark_start >= 0 && mark_end < 0)
                {
                    mark_start=selected_start;
                    mark_end=selected_end;
                    if (mark_start == mark_end) mark_start=mark_end=-1;
                }
                else { mark_start=position; mark_end=-1; }
                break;
            case 6: // Ctrl+f and Ctrl+Shift+f in legacy terminal input.
            case KEY_CTRL_F:
            case KEY_SHIFT_F5:
            {
                if (!editor_mode) break;
                int saving=input != KEY_SHIFT_F5;
                if (saving && (selected_start < 0 || selected_start == selected_end)) break;
                char name[CMD_MAX], path[CMD_MAX];
                strcpy(name, block_path);
                if (show_file_name_dialog(saving ? "Save block" : "Insert file", name) != 1 || !*name) break;
                strcpy(block_path, name);
                int error=resolve_block_path(name, path) == 0 ? 0 : errno;
                if (!error && saving)
                {
                    if (!strcmp(name, default_block_path))
                    {
                        char *slash=strrchr(path, '/');
                        *slash='\0';
                        error=mkdir_recursive(path, 0700);
                        *slash='/';
                    }
                    if (!error && write_file_range(path, lines, selected_start, selected_end-selected_start, 1) != 0)
                        error=errno;
                }
                else if (!error)
                {
                    insert=block=read_insert_file(path, num_bytes, &insert_length);
                    if (!block) error=errno;
                }
                if (error) show_errormsg(SPRINTF("Cannot %s:\n%s\n%s", saving ? "save block" : "insert file", name, strerror(error)));
                break;
            }
            case KEY_F(5):
            case KEY_F(6):
            case KEY_F(8):
            {
                if (!editor_mode || selected_start < 0 || selected_start == selected_end) break;
                if (input == KEY_F(8))
                {
                    edit_start=selected_start;
                    edit_end=selected_end;
                    break;
                }
                // Inserting inside the source would split the original selected block.
                if (position > selected_start && position < selected_end) break;
                if (input == KEY_F(6) && (position == selected_start || position == selected_end)) break;
                insert_length=selected_end-selected_start;
                if (input == KEY_F(6))
                {
                    edit_start=position < selected_start ? position : selected_start;
                    edit_end=position > selected_end ? position : selected_end;
                    insert_length=edit_end-edit_start;
                }
                block=malloc(insert_length);
                if (!block)
                {
                    show_errormsg("Not enough memory to copy the block.");
                    insert_length=0;
                    edit_end=edit_start;
                    break;
                }
                insert=block;
                if (input == KEY_F(5)) copy_text_range(lines, selected_start, selected_end, block);
                else if (position < selected_start)
                {
                    copy_text_range(lines, selected_start, selected_end, block);
                    copy_text_range(lines, position, selected_start, block+selected_end-selected_start);
                }
                else
                {
                    copy_text_range(lines, selected_end, position, block);
                    copy_text_range(lines, selected_start, selected_end, block+position-selected_end);
                }
                break;
            }
            case KEY_F(10):
            case 27:
                if (is_modified)
                {
                    int button=show_dialog(SPRINTF("File %s was modified.\nSave before close?", label), (char *[]) {"Yes", "No", "Cancel", NULL}, 2, NULL, 0, 0, 0);
                    if (button != 1 && button != 2) break;
                    if (button == 1 && save_editor_file(filename, lines, num_bytes, target) != 0)
                    {
                        show_errormsg(SPRINTF("Cannot save file:\n%s\n%s", label, strerror(errno)));
                        break;
                    }
                }
                if (position_key) save_file_position(position_file, position_key, cursor_row+1, column, position);
                goto close_editor;
            case KEY_F(2):
                if (editor_mode && show_dialog(SPRINTF("Confirm save file:\n%s", label), (char *[]) {"Save", "Cancel", NULL}, 0, NULL, 0, 0, 0) == 1)
                {
                    if (save_editor_file(filename, lines, num_bytes, target) != 0)
                        show_errormsg(SPRINTF("Cannot save file:\n%s\n%s", label, strerror(errno)));
                    else { saved_revision=revision; is_modified=0; }
                }
                break;
            case KEY_F(7):
            case KEY_SHIFT_F7:
            {
                if ((!find_str[0] || input == KEY_F(7)) && show_dialog("Enter search string:", (char *[]) {"Find", "Cancel", NULL}, 0, find_str, 0, 0, 0) != 1) break;
                if (!find_str[0]) break;
                file_lines *search_line=current_line;
                int found_row=cursor_row, offset=cursor_byte, found=-1;
                wchar_t chars[CCHARW_MAX];
                int width;
                if (offset < search_line->line_length)
                    offset+=text_cell(search_line->line+offset, search_line->line_length-offset, chars, &width);
                else offset++;
                while (search_line)
                {
                    for (; offset < search_line->line_length; offset+=text_cell(search_line->line+offset, search_line->line_length-offset, chars, &width))
                        if (text_matches(search_line->line+offset, search_line->line_length-offset, find_str))
                        {
                            found=offset;
                            break;
                        }
                    if (found >= 0) break;
                    search_line=search_line->next;
                    found_row++;
                    offset=0;
                }
                if (found < 0) show_dialog("Search string not found", (char *[]) {"OK", NULL}, 0, NULL, 0, 0, 0);
                else
                {
                    cursor_row=found_row;
                    cursor_byte=found;
                    screen_start_line=found_row;
                    screen_start_col=text_column(search_line->line, found, tab_width);
                }
                break;
            }
            case KEY_UP:
            case KEY_DOWN:
            case KEY_PPAGE:
            case KEY_NPAGE:
            {
                int step=(input == KEY_PPAGE || input == KEY_NPAGE) ? max_y-2 : 1;
                if (input == KEY_UP || input == KEY_PPAGE) step=-step;
                if (editor_mode)
                {
                    cursor_row+=step;
                    if (cursor_row < 0) cursor_row=0;
                    if (cursor_row >= num_lines) cursor_row=num_lines-1;
                    target_column=column;
                }
                else
                {
                    screen_start_line+=step;
                    int last=num_lines > max_y-2 ? num_lines-max_y+2 : 0;
                    if (screen_start_line > last) screen_start_line=last;
                    if (screen_start_line < 0) screen_start_line=0;
                    cursor_row=screen_start_line;
                    cursor_byte=0;
                }
                break;
            }
            case KEY_LEFT:
                if (!editor_mode)
                {
                    screen_start_col=screen_start_col > 10 ? screen_start_col-10 : 0;
                    break;
                }
                if (cursor_byte) cursor_byte=text_previous(current_line->line, cursor_byte);
                else if (cursor_row > 0)
                {
                    cursor_row--;
                    target_column=INT_MAX;
                }
                break;
            case KEY_RIGHT:
                if (!editor_mode) screen_start_col+=10;
                else if (cursor_byte < current_line->line_length)
                    cursor_byte=text_next(current_line->line, current_line->line_length, cursor_byte);
                else if (current_line->next)
                {
                    cursor_row++;
                    cursor_byte=0;
                }
                break;
            case KEY_HOME:
                if (editor_mode) cursor_byte=0;
                else screen_start_line=cursor_row=cursor_byte=0;
                break;
            case KEY_END:
                if (editor_mode) cursor_byte=current_line->line_length;
                else
                {
                    screen_start_line=num_lines > max_y-2 ? num_lines-max_y+2 : 0;
                    cursor_row=screen_start_line;
                    cursor_byte=0;
                }
                break;
            case KEY_RESIZE:
                getmaxyx(stdscr, max_y, max_x);
                wresize(toprow_win, 1, max_x);
                wresize(content_win, max_y-2, max_x);
                break;
            case '\n':
            case '\r':
                if (editor_mode)
                {
                    insert="\n";
                    insert_length=1;
                }
                break;
            case KEY_BACKSPACE:
                if (!editor_mode) break;
                if (cursor_byte > 0)
                    edit_start=seek+text_previous(current_line->line, cursor_byte);
                else if (cursor_row > 0) edit_start--;
                break;
            case KEY_DC:
                if (!editor_mode) break;
                if (cursor_byte < current_line->line_length)
                    edit_end=seek+text_next(current_line->line, current_line->line_length, cursor_byte);
                else if (current_line->next) edit_end++;
                break;
            case KEY_MOUSE:
            {
                if (!editor_mode) break;
                int pressed=event.bstate & BUTTON1_PRESSED;
                int released=event.bstate & (BUTTON1_RELEASED|BUTTON1_CLICKED);
                int clicked=event.bstate & BUTTON1_CLICKED;
                if (!(event.bstate & (BUTTON1_PRESSED|BUTTON1_RELEASED|BUTTON1_CLICKED|REPORT_MOUSE_POSITION))) break;
                if (drag_start < 0 && !pressed && !clicked) break;
                int outside=!wenclose(content_win, event.y, event.x);
                if (outside && drag_start < 0) break;
                if (event.y < 1) event.y=1;
                if (event.y >= max_y-1) event.y=max_y-2;
                if (event.x < 0) event.x=0;
                if (event.x >= max_x) event.x=max_x-1;
                cursor_row=screen_start_line+event.y-1;
                if (cursor_row >= num_lines) cursor_row=num_lines-1;
                off_t mouse_position;
                file_lines *line=line_at_row(lines, cursor_row, &mouse_position);
                cursor_byte=text_offset(line->line, line->line_length, screen_start_col+event.x, tab_width);
                mouse_position+=cursor_byte;
                // A press clears the old block; subsequent motion selects from this anchor.
                if (drag_start >= 0)
                {
                    mark_start=mouse_position < drag_start ? mouse_position : drag_start;
                    mark_end=mouse_position > drag_start ? mouse_position : drag_start;
                    if (mark_start == mark_end) mark_start=mark_end=-1;
                }
                else
                {
                    mark_start=mark_end=-1;
                    if (pressed) drag_start=mouse_position;
                }
                if (released) drag_start=-1;
                break;
            }
            default:
                if (input == '\t') strcpy(input_text, "\t");
                if (editor_mode && input_text[0])
                {
                    insert=input_text;
                    insert_length=strlen(input_text);
                }
                break;
        }
        undo_entry *entry=NULL;
        int changed_text=edit_start != edit_end || insert_length;
        if (changed_text)
        {
            entry=remember_edit(lines, before, edit_start, edit_end, insert_length);
            if (!entry || replace_text_range(lines, edit_start, edit_end, insert, insert_length, &num_lines) != 0)
            {
                show_errormsg(SPRINTF("Cannot edit file:\n%s", strerror(errno)));
                free(entry);
                entry=NULL;
            }
            else
            {
                num_bytes+=insert_length-(edit_end-edit_start);
                position=edit_start+insert_length;
                if (input == KEY_F(5))
                {
                    position=edit_start;
                    mark_start=selected_start;
                    mark_end=selected_end;
                }
                mark_start=move_mark(mark_start, edit_start, edit_end, insert_length, 1);
                mark_end=move_mark(mark_end, edit_start, edit_end, insert_length, 0);
                if (input == KEY_F(6))
                {
                    off_t length=selected_end-selected_start;
                    mark_start=edit_start;
                    if (seek+cursor_byte > selected_end) mark_start=edit_end-length;
                    mark_end=mark_start+length;
                    position=mark_start;
                }
                if (input == KEY_F(8)) mark_start=mark_end=-1;
                // An edit may join a base character to existing combining marks.
                off_t *marks[]={&mark_start, &mark_end};
                for (int i=0; i < 2; i++)
                    if (*marks[i] >= 0)
                    {
                        off_t offset=*marks[i];
                        file_lines *line=line_at_position(lines, &offset, NULL);
                        int column=text_column(line->line, offset, tab_width);
                        *marks[i]+=text_offset(line->line, line->line_length, column, tab_width)-offset;
                    }
                if (mark_start == mark_end) mark_start=mark_end=-1;
                line_at_position(lines, &position, &cursor_row);
                cursor_byte=position;
                revision=++next_revision;
                is_modified=revision != saved_revision;
            }
        }
        free(block);
        if (target_column >= 0)
        {
            current_line=line_at_row(lines, cursor_row, NULL);
            cursor_byte=text_offset(current_line->line, current_line->line_length, target_column, tab_width);
        }
        if (editor_mode && !changed_text &&
            (before.row != cursor_row || before.byte != cursor_byte || before.top != screen_start_line ||
             before.left != screen_start_col || before.mark_start != mark_start || before.mark_end != mark_end))
        {
            entry=remember_edit(lines, before, 0, 0, 0);
            if (!entry)
            {
                cursor_row=before.row; cursor_byte=before.byte;
                screen_start_line=before.top; screen_start_col=before.left;
                mark_start=before.mark_start; mark_end=before.mark_end;
                show_errormsg("Not enough memory for undo");
            }
        }
        if (entry) { entry->next=undo; undo=entry; }
    }

close_editor:
    free(position_key);
    while (undo) { undo_entry *previous=undo->next; free(undo); undo=previous; }
    if (editor_mode)
    {
        mousemask(saved_mousemask, NULL);
        mouseinterval(saved_mouseinterval);
        mouse_tracking((saved_mousemask & REPORT_MOUSE_POSITION) != 0);
    }
    delwin(toprow_win);
    delwin(content_win);
    free_file_lines(lines);
    return 0;
}
