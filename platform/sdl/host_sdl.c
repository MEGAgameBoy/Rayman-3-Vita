/*
 * Desktop host (SDL2): window, keyboard/gamepad, audio. For development.
 *   keys: arrows=stick, X=A, Z=B, C=X, V=Y, Enter=Start, A/S=L/R, D=Z, IJKL=C-stick
 *   usage: r3vita disc.iso        (R3V_GL=0: software renderer instead of GL)
 */
#include "../host.h"
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int gc_boot(const char *disc_path);
void gc_run(void);

static SDL_Window *s_win;
static SDL_Renderer *s_ren;
static SDL_Texture *s_tex;
static SDL_GLContext s_glctx;
static __thread int s_gl_current;
static SDL_AudioDeviceID s_audio;
static SDL_GameController *s_pad;
static const char *s_disc;
static volatile int s_quit;

void host_init(int argc, char **argv) {
    s_disc = argc > 1 ? argv[1] : NULL;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0)
        host_fatal("SDL_Init: %s", SDL_GetError());
    s_win = SDL_CreateWindow("r3vita", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 720,
                             SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL);
    SDL_AudioSpec want = { 0 }, have;
    want.freq = 32000; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 512;
    s_audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (s_audio) SDL_PauseAudioDevice(s_audio, 0);
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i)) { s_pad = SDL_GameControllerOpen(i); break; }
}

void host_shutdown(void) { SDL_Quit(); }
int host_should_quit(void) { return s_quit; }
const char *host_disc_path(void) { return s_disc; }
const char *host_save_dir(void) { return "."; }

static void pump(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) if (e.type == SDL_QUIT) { s_quit = 1; exit(0); }
}

void host_present(const uint32_t *px, int w, int h, int stride) {
    pump();
    if (!s_ren) {                                   /* software renderer */
        s_ren = SDL_CreateRenderer(s_win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        SDL_RenderSetLogicalSize(s_ren, 640, 480);
        s_tex = SDL_CreateTexture(s_ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, 640, 528);
    }
    SDL_Rect r = { 0, 0, w, h };
    SDL_UpdateTexture(s_tex, &r, px, stride * 4);
    SDL_RenderClear(s_ren);
    SDL_RenderCopy(s_ren, s_tex, &r, NULL);
    SDL_RenderPresent(s_ren);
}

int host_gl_init(void) {
    const char *e = getenv("R3V_GL");
    if (e && *e == '0') return 0;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    s_glctx = SDL_GL_CreateContext(s_win);
    if (!s_glctx) { host_log("GL: %s; using the software renderer", SDL_GetError()); return 0; }
    s_gl_current = 1;
    SDL_GL_SetSwapInterval(0);
    return 1;
}
void host_gl_size(int *w, int *h) { SDL_GL_GetDrawableSize(s_win, w, h); }
void host_gl_acquire(void) {
    if (s_gl_current) return;
    SDL_GL_MakeCurrent(s_win, s_glctx);
    s_gl_current = 1;
}
void host_gl_release(void) {
    if (!s_gl_current) return;
    SDL_GL_MakeCurrent(s_win, NULL);
    s_gl_current = 0;
}
void host_gl_swap(void) { pump(); SDL_GL_SwapWindow(s_win); }

static uint8_t axis(int v) { return (uint8_t)(128 + v / 330); }

void host_poll_pad(int port, host_pad *o) {
    memset(o, 0, sizeof *o);
    o->stick_x = o->stick_y = o->c_x = o->c_y = 0x80;
    if (port != 0) return;
    o->connected = 1;
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    if (k[SDL_SCANCODE_X]) o->buttons |= PAD_A;
    if (k[SDL_SCANCODE_Z]) o->buttons |= PAD_B;
    if (k[SDL_SCANCODE_C]) o->buttons |= PAD_X;
    if (k[SDL_SCANCODE_V]) o->buttons |= PAD_Y;
    if (k[SDL_SCANCODE_RETURN]) o->buttons |= PAD_START;
    if (k[SDL_SCANCODE_D]) o->buttons |= PAD_Z;
    if (k[SDL_SCANCODE_A]) { o->buttons |= PAD_L; o->trig_l = 255; }
    if (k[SDL_SCANCODE_S]) { o->buttons |= PAD_R; o->trig_r = 255; }
    if (k[SDL_SCANCODE_LEFT]) o->stick_x = 0x80 - 100;
    if (k[SDL_SCANCODE_RIGHT]) o->stick_x = 0x80 + 100;
    if (k[SDL_SCANCODE_UP]) o->stick_y = 0x80 + 100;
    if (k[SDL_SCANCODE_DOWN]) o->stick_y = 0x80 - 100;
    if (k[SDL_SCANCODE_J]) o->c_x = 0x80 - 100;
    if (k[SDL_SCANCODE_L]) o->c_x = 0x80 + 100;
    if (k[SDL_SCANCODE_I]) o->c_y = 0x80 + 100;
    if (k[SDL_SCANCODE_K]) o->c_y = 0x80 - 100;
    if (s_pad) {
        SDL_GameController *p = s_pad;
        if (SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_A)) o->buttons |= PAD_A;
        if (SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_X)) o->buttons |= PAD_B;
        if (SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_B)) o->buttons |= PAD_X;
        if (SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_Y)) o->buttons |= PAD_Y;
        if (SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_START)) o->buttons |= PAD_START;
        if (SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) o->buttons |= PAD_Z;
        int lt = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int rt = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        if (lt > 8000) { o->buttons |= PAD_L; o->trig_l = (uint8_t)(lt >> 7); }
        if (rt > 8000) { o->buttons |= PAD_R; o->trig_r = (uint8_t)(rt >> 7); }
        int lx = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_LEFTX), ly = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_LEFTY);
        int rx = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_RIGHTX), ry = SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_RIGHTY);
        if (abs(lx) > 4000) o->stick_x = axis(lx);
        if (abs(ly) > 4000) o->stick_y = axis(-ly);
        if (abs(rx) > 4000) o->c_x = axis(rx);
        if (abs(ry) > 4000) o->c_y = axis(-ry);
    }
}

void host_audio_push(const int16_t *s, int frames, int rate) {
    (void)rate;
    if (s_audio && SDL_GetQueuedAudioSize(s_audio) < 32000 * 4 / 5)
        SDL_QueueAudio(s_audio, s, (Uint32)frames * 4);
}

int main(int argc, char **argv) {
    host_init(argc, argv);
    if (!s_disc) host_fatal("usage: %s disc.iso", argv[0]);
    if (!gc_boot(s_disc)) return 1;
    gc_run();
    return 0;
}

void host_busy(int on) { (void)on; }
