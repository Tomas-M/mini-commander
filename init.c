#include "includes.h"
#include "types.h"
#include "globals.h"


SCREEN *screen = NULL;

// Both terminal Alt sequences and the Esc prefix use these bindings.
static const struct { const char *sequence; wint_t key; int result, code; } alt_keys[]={
    {"\033s", 's', OK, KEY_ALT_s},
    {"\033a", 'a', OK, KEY_ALT_a},
    {"\033p", 'p', OK, KEY_ALT_p},
    {"\033n", 'n', OK, KEY_ALT_n},
    {"\033g", 'g', OK, KEY_ALT_g},
    {"\033\n", '\n', OK, KEY_ALT_ENTER},
    {"\033\r", '\r', OK, KEY_ALT_ENTER}
};

// Resolve the second key of an Esc chord using the registered Alt bindings.
int alt_key_code(wint_t key, int result)
{
    if (result == KEY_CODE_YES && key == KEY_ENTER) { key='\n'; result=OK; }
    for (size_t i=0; i < sizeof(alt_keys)/sizeof(*alt_keys); i++)
        if (alt_keys[i].key == key && alt_keys[i].result == result) return alt_keys[i].code;
    return 0;
}

void initialize_ncurses() {
    if (screen) return;

    // Decode terminal text using the user's locale without changing date/number formats.
    setlocale(LC_CTYPE, "");

    const char *terms[] = {NULL, "xterm", "xfce", "linux"};
    screen = NULL;
    for (int i = 0; i < 4 && screen == NULL; ++i) {
        screen = newterm(terms[i], stdout, stdin);
    }

    if (screen == NULL) {
        // last attempt
        initscr();
    }
}


void init_screen() {
    initialize_ncurses();
    refresh();
    mouseinterval(50);
    mousemask(ALL_MOUSE_EVENTS|REPORT_MOUSE_POSITION, NULL);
    mouse_tracking(1);
    ESCDELAY = 50;
    start_color();
    raw();
    keypad(stdscr, TRUE);
    // Let wide-character input decode Alt and alternate function-key sequences.
    for (size_t i=0; i < sizeof(alt_keys)/sizeof(*alt_keys); i++)
        define_key(alt_keys[i].sequence, alt_keys[i].code);
    define_key("\033[1~", KEY_HOME);
    define_key("\033[2~", KEY_IC);
    define_key("\033[4~", KEY_END);
    define_key("\033[12~", KEY_F(2));
    define_key("\033[13~", KEY_F(3));
    define_key("\033[14~", KEY_F(4));
    define_key("\033[28~", KEY_SHIFT_F5);
    define_key("\033[29~", KEY_SHIFT_F6);
    define_key("\033[31~", KEY_SHIFT_F5);
    define_key("\033[32~", KEY_SHIFT_F6);
    define_key("\033[33~", KEY_SHIFT_F7);
    define_key("\033[15;2~", KEY_SHIFT_F5);
    define_key("\033[17;2~", KEY_SHIFT_F6);
    define_key("\033[18;2~", KEY_SHIFT_F7);
    // CSI-u and xterm extended keyboard modes can report Shift separately.
    define_key("\033[102;5u", KEY_CTRL_F);
    define_key("\033[70;5u", KEY_CTRL_F);
    define_key("\033[27;5;102~", KEY_CTRL_F);
    define_key("\033[27;5;70~", KEY_CTRL_F);
    define_key("\033[102;6u", KEY_CTRL_F);
    define_key("\033[102:70;6u", KEY_CTRL_F);
    define_key("\033[70;6u", KEY_CTRL_F);
    define_key("\033[27;6;102~", KEY_CTRL_F);
    define_key("\033[27;6;70~", KEY_CTRL_F);
    noecho();
    curs_set(1);

    // Each row defines one color pair; monochrome preserves light dialog/footer backgrounds.
    static const short palette[][3]={
        {COLOR_WHITE_ON_BLACK, COLOR_WHITE, COLOR_BLACK},
        {COLOR_BLACK_ON_WHITE, COLOR_BLACK, COLOR_WHITE},
        {COLOR_WHITE_ON_RED, COLOR_WHITE, COLOR_RED},
        {COLOR_WHITE_ON_BLUE, COLOR_WHITE, COLOR_BLUE},
        {COLOR_YELLOW_ON_BLUE, COLOR_YELLOW, COLOR_BLUE},
        {COLOR_GREEN_ON_BLUE, COLOR_GREEN, COLOR_BLUE},
        {COLOR_RED_ON_BLUE, COLOR_RED, COLOR_BLUE},
        {COLOR_MAGENTA_ON_BLUE, COLOR_MAGENTA, COLOR_BLUE},
        {COLOR_CYAN_ON_BLUE, COLOR_CYAN, COLOR_BLUE},
        {COLOR_CYAN_ON_BLACK, COLOR_CYAN, COLOR_BLACK},
        {COLOR_YELLOW_ON_CYAN, COLOR_YELLOW, COLOR_CYAN},
        {COLOR_BLACK_ON_CYAN, COLOR_BLACK, COLOR_CYAN},
        {COLOR_BLACK_ON_CYAN_BTN, COLOR_BLACK, COLOR_CYAN},
        {COLOR_BLACK_ON_CYAN_PMPT, COLOR_BLACK, COLOR_CYAN},
        {COLOR_BLUE_ON_WHITE, COLOR_BLUE, COLOR_WHITE},
        {COLOR_BLUE_ON_CYAN, COLOR_BLUE, COLOR_CYAN}
    };
    for (size_t i=0; i < sizeof(palette)/sizeof(*palette); i++) {
        short pair=palette[i][0], foreground=palette[i][1], background=palette[i][2];
        if (!color_enabled) {
            int light=pair == COLOR_BLACK_ON_WHITE || pair == COLOR_BLACK_ON_CYAN || pair == COLOR_BLUE_ON_WHITE;
            foreground=light ? COLOR_BLACK : COLOR_WHITE;
            background=light ? COLOR_WHITE : COLOR_BLACK;
        }
        init_pair(pair, foreground, background);
    }
}

void cleanup() {
    delwin(win1);
    delwin(win2);
    mouse_tracking(0);
    endwin();
}

void redraw_ui() {
   // Get screen dimensions
   int maxY, maxX;
   getmaxyx(stdscr, maxY, maxX);

   draw_windows(maxY, maxX);
   draw_buttons(maxY, maxX, panel_buttons);
   update_cmd();
}
