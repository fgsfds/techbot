/*
 * port_qsave.c - quicksave / quickload (one slot per episode, TECHBOTn.QSV).
 *
 * Both run at the same point of a game frame (the original's in-game hotkey
 * section, next to the sound toggle and pause), so loading puts the game
 * back into exactly the state it was saved in.  A snapshot holds:
 *   - every global in globals.def (the complete game state of DN1.EXE)
 *   - the actor routine list, as indices into a fixed table
 *   - the far-heap arena (live map, plus sprite data and the USERDEMO buffer)
 *   - EGA memory (both pages and the tile cache) and the adapter registers
 *   - the two statics outside globals.def (sound position, shot flag)
 * The saved display pages restore the visible frame. Graphics caches are
 * rebuilt or retained from the current game files so edited PNGs stay active.
 */
#include "dn1.h"
#include "port.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef struct { const char *name; void *addr; unsigned ds_off; unsigned size; } StateVar;
extern const StateVar state_map[];
extern uint8_t *heap_arena;
extern size_t heap_arena_size;
extern uint8_t player_shot_pass;
size_t   ega_regs_size(void);
void     ega_regs_get(uint8_t *b);
void     ega_regs_set(const uint8_t *b);
uint16_t sound_get_pos(void);
void     sound_set_pos(uint16_t p);
void ui_box(int x, int row, int h);
void ui_text(const char *s, int x, int row);

/* every routine the level loader can register (game.c), in a fixed order;
 * the file stores positions in this list instead of code addresses */
#define A(f) void f(void);
#define ACTORS(X) X(act_balloons) X(act_biters) X(act_bombs) X(act_boots) X(act_boss) \
    X(act_bridge) X(act_card) X(act_claws) X(act_conveyors) X(act_dynamite) X(act_fans) \
    X(act_ffields_h) X(act_ffields_v) X(act_firemonsters) X(act_firewheels) X(act_flags) \
    X(act_flamers_l) X(act_flamers_r) X(act_floatbots) X(act_floorspikes) X(act_floppies) \
    X(act_footballs) X(act_greyboxes) X(act_guns) X(act_helis) X(act_hopbots) X(act_joysticks) \
    X(act_keydoors) X(act_keys) X(act_letters) X(act_minibots) X(act_molecules) X(act_rabbits) \
    X(act_radios) X(act_reactor) X(act_robohand) X(act_rockets) X(act_signs) X(act_snake) \
    X(act_soda) X(act_spikes) X(act_static_bombs) X(act_tele_a) X(act_tele_b) X(act_turkeys) \
    X(act_walkway) X(act_wheelbots)
ACTORS(A)
#undef A
#define A(f) f,
static ActorFn const actor_table[] = { ACTORS(A) };
#undef A
#define N_ACTORS ((int)(sizeof actor_table / sizeof actor_table[0]))

volatile uint8_t port_qs_request;

static const char magic[8] = { 'D', 'N', '1', 'Q', 'S', 'A', 'V', 'E' };
#define QS_VERSION 1u

/* one quicksave slot per episode: TECHBOT1.QSV, TECHBOT2.QSV, TECHBOT3.QSV */
static const char *qsv_name(void)
{
    static char n[16];
    snprintf(n, sizeof n, "TECHBOT%d.QSV", episode);
    return pack_file_name(n);            /* a pack's is its own */
}
/* quicksaves from before the Techbot name (DNnPORT.QSV) still load */
static FILE *qsv_open_read(void)
{
    char old[16];
    FILE *f = fopen(game_path(qsv_name()), "rb");
    if (f) return f;
    snprintf(old, sizeof old, "DN%dPORT.QSV", episode);
    return fopen(game_path(old), "rb");
}

static size_t globals_size(void)
{
    const StateVar *v;
    size_t n = 0;
    for (v = state_map; v->name; v++) n += v->size;
    return n;
}

/* ---- message in the same box the original uses for its in-game toggles */
static void message(const char *line)
{
    int x = 2;
    ui_box(x, 3, 2);
    WRITE_MODE_NORMAL();
    ui_text("Quicksave", x + 2 + (22 - 9) / 2, 7);
    ui_text(line, x + 2 + (22 - (int)strlen(line)) / 2, 9);
    pf_present();
    pf_delay_ms(700);
}

static void put32(FILE *f, uint32_t v) { fputc(v & 0xFF, f); fputc((v >> 8) & 0xFF, f); fputc((v >> 16) & 0xFF, f); fputc(v >> 24, f); }
static uint32_t get32(FILE *f) { uint32_t v = (uint32_t)fgetc(f); v |= (uint32_t)fgetc(f) << 8; v |= (uint32_t)fgetc(f) << 16; v |= (uint32_t)fgetc(f) << 24; return v; }

/* ---- the quicksave in the restore list: its level and score, read from
 * the snapshot (the globals block, in state_map order) */
int port_qs_info(int *lvl_index, long *sc)
{
    const StateVar *v;
    char m[8];
    long off = 8 + 16;
    int got = 0;
    FILE *f = qsv_open_read();
    if (!f) return 0;
    if (fread(m, 8, 1, f) != 1 || memcmp(m, magic, 8) || get32(f) != QS_VERSION ||
        get32(f) != globals_size() || get32(f) != heap_arena_size || get32(f) != ega_regs_size()) { fclose(f); return 0; }
    for (v = state_map; v->name; v++) {
        if (!strcmp(v->name, "level_index") || !strcmp(v->name, "score")) {
            uint8_t b[4] = { 0, 0, 0, 0 };
            fseek(f, off, SEEK_SET);
            if (fread(b, v->size < 4 ? v->size : 4, 1, f) != 1) break;
            if (v->name[0] == 'l') { *lvl_index = (int16_t)(b[0] | b[1] << 8); got |= 1; }
            else { *sc = (long)(int32_t)((uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24); got |= 2; }
        }
        off += v->size;
    }
    fclose(f);
    return got == 3;
}

/* chosen from the restore list: start the game as a restore does, then load
 * the snapshot before the first frame of play (see play_level_loop) */
int port_resume_qs;

/* The RGB5 trailer stores exact source spans. Older quicksaves remain readable. */
static const char hires_color_magic[4] = { 'R', 'G', 'B', '5' };
static const char grid_color_magic[4] = { 'R', 'G', 'B', '4' };
static const char quad_color_magic[4] = { 'R', 'G', 'B', '3' };
static const char color_magic[4] = { 'R', 'G', 'B', '2' };
static const char legacy_color_magic[4] = { 'R', 'G', 'B', '1' };
int art_write_display(FILE *file, int hires);
int port_replace_file(const char *tmp, const char *destination);
ArtPixel *art_read_display(FILE *file, ArtPixel latch[8], int format);
ArtPixel *art_read_legacy_display(FILE *file, ArtPixel latch[8]);

void port_quicksave(void)
{
    const StateVar *v;
    uint8_t regs[64], idx[100];
    char destination[1024], tmp[sizeof destination + sizeof ".tmp"];
    int i, j, failed = 0;
    uint16_t sp = sound_get_pos();
    FILE *f;
    snprintf(destination, sizeof destination, "%s", game_path(qsv_name()));
    snprintf(tmp, sizeof tmp, "%s.tmp", destination);
    f = fopen(tmp, "wb");
    if (!f) { message("Could not save!"); return; }
    for (i = 0; i < 100; i++) {
        idx[i] = 0xFF;
        for (j = 0; j < N_ACTORS; j++) if (actor_fns[i] == actor_table[j]) idx[i] = (uint8_t)j;
    }
    fwrite(magic, 8, 1, f);
    put32(f, QS_VERSION);
    put32(f, (uint32_t)globals_size());
    put32(f, (uint32_t)heap_arena_size);
    put32(f, (uint32_t)ega_regs_size());
    for (v = state_map; v->name; v++) fwrite(v->addr, v->size, 1, f);
    fwrite(idx, 100, 1, f);
    fputc(sp & 0xFF, f); fputc(sp >> 8, f); fputc(player_shot_pass, f);
    fwrite(heap_arena, heap_arena_size, 1, f);
    for (i = 0; i < 4; i++) fwrite(ega_planes[i], 0x10000, 1, f);
    ega_regs_get(regs);
    fwrite(regs, ega_regs_size(), 1, f);
    if (art_has_color) {
        int hires = art_has_hires();
        failed = fwrite(hires ? hires_color_magic : color_magic, sizeof color_magic, 1, f) != 1 ||
                 !art_write_display(f, hires);
    }
    if (ferror(f)) failed = 1;
    if (fclose(f) != 0) failed = 1;
    if (!failed && !port_replace_file(tmp, destination)) failed = 1;
    if (failed) remove(tmp);
    message(failed ? "Could not save!" : "Game saved.");
}

int port_quickload(void)
{
    const StateVar *v;
    uint8_t regs[64], idx[100], *globals, *arena, *planes;
    ArtPixel *colors = NULL, color_latch[8];
    char m[8];
    size_t gsz = globals_size(), off;
    uint16_t sp;
    uint8_t shot;
    int i, ok;
    FILE *f = qsv_open_read();
    if (!f) { message("No quicksave yet."); return 0; }
    ok = fread(m, 8, 1, f) == 1 && !memcmp(m, magic, 8) && get32(f) == QS_VERSION &&
         get32(f) == gsz && get32(f) == heap_arena_size && get32(f) == ega_regs_size();
    globals = (uint8_t *)malloc(gsz);
    arena = (uint8_t *)malloc(heap_arena_size);
    planes = (uint8_t *)malloc(4 * 0x10000);
    /* read everything first: a short or foreign file must not leave the
     * game half-restored */
    ok = ok && globals && arena && planes &&
         fread(globals, gsz, 1, f) == 1 && fread(idx, 100, 1, f) == 1;
    if (ok) { int lo = fgetc(f), hi = fgetc(f), s = fgetc(f); ok = s != EOF; sp = (uint16_t)(lo | (hi << 8)); shot = (uint8_t)s; }
    ok = ok && fread(arena, heap_arena_size, 1, f) == 1 && fread(planes, 4 * 0x10000, 1, f) == 1 &&
         fread(regs, ega_regs_size(), 1, f) == 1;
    if (ok) {
        size_t trailer = fread(m, 1, sizeof color_magic, f);
        if (trailer == sizeof color_magic) {
            if (!memcmp(m, hires_color_magic, sizeof hires_color_magic)) colors = art_read_display(f, color_latch, 5);
            else if (!memcmp(m, grid_color_magic, sizeof grid_color_magic)) colors = art_read_display(f, color_latch, 4);
            else if (!memcmp(m, quad_color_magic, sizeof quad_color_magic)) colors = art_read_display(f, color_latch, 3);
            else if (!memcmp(m, color_magic, sizeof color_magic)) colors = art_read_display(f, color_latch, 0);
            else if (!memcmp(m, legacy_color_magic, sizeof legacy_color_magic)) colors = art_read_legacy_display(f, color_latch);
        }
        ok = trailer == 0 ? !ferror(f) : colors != NULL;
    }
    for (i = 0; ok && i < 100; i++) if (idx[i] != 0xFF && idx[i] >= N_ACTORS) ok = 0;
    fclose(f);
    if (ok) {
        for (v = state_map, off = 0; v->name; v++) { memcpy(v->addr, globals + off, v->size); off += v->size; }
        for (i = 0; i < 100; i++) actor_fns[i] = idx[i] == 0xFF ? NULL : actor_table[idx[i]];
        sound_set_pos(sp);
        player_shot_pass = shot;
        /* Keep the sprite banks and shared tile cache loaded at startup. The
         * saved map, demos and display pages are still restored verbatim. */
        off = (size_t)(demo_user - heap_arena);
        memcpy(heap_arena, arena, (size_t)(font_gfx - heap_arena));
        memcpy(demo_user, arena + off, heap_arena_size - off);
        if (art_has_color) {
            art_clear_legacy_state();
            art_release_samples();
        }
        if (colors) {
            memcpy(art_vram, colors, ART_DISPLAY_PIXELS * sizeof *colors);
            memcpy(art_latch, color_latch, sizeof art_latch);
            art_has_color = 1;
        }
        for (i = 0; i < 4; i++) {
            memcpy(ega_planes[i], planes + i * 0x10000, 0x4000);
            memcpy(ega_planes[i] + 0x8000, planes + i * 0x10000 + 0x8000, 0x8000);
        }
        reload_level_backdrops();
        ega_regs_set(regs);
        pf_speaker(0);
        /* the snapshot was taken with the quicksave key down: resume as if it
         * had just been released, so the play loop doesn't save again */
        last_scancode = (uint8_t)(cfg.key_qsave | 0x80);
        dl_reset();
        shots_spent_clear();             /* spent shots are not part of the snapshot */
    }
    free(globals); free(arena); free(planes); free(colors);
    message(ok ? "Game loaded." : "Quicksave unusable.");
    return ok;
}
