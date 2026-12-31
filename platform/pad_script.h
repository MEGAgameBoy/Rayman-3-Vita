/* Buttons from a timeline, for test runs (included by the hosts). */
/* R3V_PAD_SCRIPT="120:START,126:-,300:A+SUP": from presented frame N on,
 * hold the listed buttons until the next entry. Names: A B X Y Z L R START
 * UP DOWN LEFT RIGHT (d-pad), SUP SDOWN SLEFT SRIGHT (main stick), CUP CDOWN
 * CLEFT CRIGHT (C-stick), '-' for nothing, or a hex button mask.
 * "@file" reads the timeline from a file (on the Vita, whose config.txt lines are
 * short: for tests in an emulator). */
typedef struct { int frame; host_pad pad; } pad_step;
static pad_step s_script[256];
static int s_nscript = -1;

static void parse_pad(const char *tok, host_pad *p) {
    static const struct { const char *n; uint16_t b; } names[] = {
        {"A", PAD_A}, {"B", PAD_B}, {"X", PAD_X}, {"Y", PAD_Y}, {"Z", PAD_Z}, {"L", PAD_L},
        {"R", PAD_R}, {"START", PAD_START}, {"UP", PAD_UP}, {"DOWN", PAD_DOWN},
        {"LEFT", PAD_LEFT}, {"RIGHT", PAD_RIGHT} };
    memset(p, 0, sizeof *p);
    p->stick_x = p->stick_y = p->c_x = p->c_y = 0x80;
    p->connected = 1;
    char buf[128];
    snprintf(buf, sizeof buf, "%s", tok);
    for (char *t = strtok(buf, "+"); t; t = strtok(NULL, "+")) {
        int found = 0;
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
            if (!strcmp(t, names[i].n)) { p->buttons |= names[i].b; found = 1; }
        if (!strcmp(t, "SUP")) { p->stick_y = 0x80 + 100; found = 1; }
        if (!strcmp(t, "SDOWN")) { p->stick_y = 0x80 - 100; found = 1; }
        if (!strcmp(t, "SLEFT")) { p->stick_x = 0x80 - 100; found = 1; }
        if (!strcmp(t, "SRIGHT")) { p->stick_x = 0x80 + 100; found = 1; }
        if (!strcmp(t, "CUP")) { p->c_y = 0x80 + 100; found = 1; }
        if (!strcmp(t, "CDOWN")) { p->c_y = 0x80 - 100; found = 1; }
        if (!strcmp(t, "CLEFT")) { p->c_x = 0x80 - 100; found = 1; }
        if (!strcmp(t, "CRIGHT")) { p->c_x = 0x80 + 100; found = 1; }
        if (!found && strcmp(t, "-")) p->buttons |= (uint16_t)strtoul(t, NULL, 16);
    }
    if (p->buttons & PAD_L) p->trig_l = 255;
    if (p->buttons & PAD_R) p->trig_r = 255;
}

static void load_script(void) {
    s_nscript = 0;
    const char *sc = getenv("R3V_PAD_SCRIPT");
    if (!sc) return;
    static char buf[8192];
    if (sc[0] == '@') {
        FILE *f = fopen(sc + 1, "r");
        size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
        buf[n] = 0;
        if (f) fclose(f);
    } else snprintf(buf, sizeof buf, "%s", sc);
    char *save = NULL;
    for (char *e = strtok_r(buf, ",", &save); e && s_nscript < 256; e = strtok_r(NULL, ",", &save)) {
        char *colon = strchr(e, ':');
        if (!colon) continue;
        *colon = 0;
        s_script[s_nscript].frame = atoi(e);
        parse_pad(colon + 1, &s_script[s_nscript].pad);
        s_nscript++;
    }
    host_log("pad script: %d steps", s_nscript);
}

/* what the script holds at a frame; 0: no script */
static int pad_script(int frame, host_pad *out) {
    if (s_nscript < 0) load_script();
    for (int i = 0; i < s_nscript && s_script[i].frame <= frame; i++) *out = s_script[i].pad;
    return s_nscript > 0;
}
