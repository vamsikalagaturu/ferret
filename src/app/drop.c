#include "app.h"
#include "vfs/trash.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Files dropped from another app are copied (moved with Shift held) into the folder shown, or into the folder row
 * they were dropped on; in the split view, the pane's they were dropped on. */
void drop_poll(void)
{
    if (!IsFileDropped()) return;
    FilePathList dropped = LoadDroppedFiles();
    fr_strs uris = {0};
    for (unsigned i = 0; i < dropped.count; i++)
        if (dropped.paths[i][0] == '/') FR_PUSH(uris, fr_uri_from_path(dropped.paths[i]));
    UnloadDroppedFiles(dropped);
    Vector2 at = plat_mouse();
    if (app_split() && CheckCollisionPointRec(at, app.pane_rect[!tabs.v[tabs.cur].side])) browser_enter(tabs_other(&tabs));
    fr_item *it = br.uri && !ops_dialog_open() ? view_item_at(at) : NULL;
    char *dest = it && it->e.is_dir && !it->placeholder ? fr_uri_join(br.uri, it->e.name) : br.uri ? fr_strdup(br.uri) : NULL;
    /* already there, or onto itself (a drag from ferret let go where it started): nothing to do */
    for (int i = uris.n - 1; dest && i >= 0; i--) {
        char *parent = fr_uri_parent(uris.v[i]);
        if (!strcmp(uris.v[i], dest) || (parent && !strcmp(parent, dest))) {
            free(uris.v[i]);
            uris.v[i] = uris.v[--uris.n];
        }
        free(parent);
    }
    int move = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
    if (uris.n && dest && fr_trash_is_root(dest)) ui_toast("Drop files on a folder; Delete moves them to the trash");
    else if (uris.n && dest) fr_job_submit(move ? JOB_MOVE : JOB_COPY, &uris, dest);
    free(dest);
    fr_strs_free(&uris);
    tabs_sync();
    ui.dirty = 1;
}

/* A press on a row that moves a few dp with the button held drags the selection out to another app, or the row
 * alone when it is not selected; local folders only. */
static struct {
    char *name;
    Vector2 at;
} press;

/* the drag's picture: the item's icon and name, or how many, on a chip. Drawn at the screen's whole scale, since a
 * Wayland buffer scale is an integer; its sides are multiples of it. */
static Image drag_chip(const fr_item *it, int count, int k)
{
    float keep = ui.scale;
    ui.scale = (float)k;
    char many[32];
    snprintf(many, sizeof many, "%d items", count);
    const char *text = count > 1 ? many : it->e.name;
    float tw = fminf(ui_text_width(text, 14, FONT_REGULAR), DP(220));
    int w = (int)ceilf((DP(44) + tw) / k) * k, h = (int)ceilf(DP(34) / k) * k;
    RenderTexture2D rt = LoadRenderTexture(w, h);
    BeginTextureMode(rt);
    ClearBackground(BLANK);
    Rectangle r = {0, 0, (float)w, (float)h};
    ui_round(r, 8, theme.surface_hi);
    ui_round_line(r, 8, theme.border);
    ui_icon(count > 1 ? "copy" : kind_icon(it->kind), (Rectangle){DP(10), 0, DP(20), r.height}, 18,
            count > 1 ? theme.text_dim : kind_color(it->kind));
    ui_text_box(text, (Rectangle){DP(36), 0, tw, r.height}, 14, FONT_REGULAR, theme.text, ALIGN_LEFT, 1);
    EndTextureMode();
    Image img = LoadImageFromTexture(rt.texture);
    UnloadRenderTexture(rt);
    ImageFlipVertical(&img);
    ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    ui.scale = keep;
    return img;
}

static int item_held(const fr_item *it)
{
    unsigned row = ui_id(it->e.name, (int)ui_id("row", 0)), tile = ui_id(it->e.name, (int)ui_id("tile", 0));
    return ui.active && (ui.active == row || ui.active == tile);
}

void drag_poll(void)
{
    if (ui.touch) return;
    tabs_sync();
    if (ui.pressed) {
        free(press.name);
        press.name = NULL;
        fr_item *it = br.uri && fr_uri_local(br.uri) && !ops_dialog_open() ? view_item_at(ui.mouse) : NULL;
        if (it && !it->placeholder && item_held(it)) press.name = fr_strdup(it->e.name), press.at = ui.mouse;
        return;
    }
    if (!press.name) return;
    int v = -1;
    for (int i = 0; i < br.view.n && v < 0; i++)
        if (!strcmp(browser_item(i)->e.name, press.name)) v = i;
    if (!ui.down || v < 0 || !item_held(browser_item(v))) {
        free(press.name);
        press.name = NULL;
        return;
    }
    if (fabsf(ui.mouse.x - press.at.x) < DP(8) && fabsf(ui.mouse.y - press.at.y) < DP(8)) return;
    free(press.name);
    press.name = NULL;
    fr_item *it = browser_item(v);
    if (!it->selected) {
        browser_clear_selection();
        browser_set_selected(br.view.v[v], 1);
        br.cursor = br.anchor = v;
    }
    fr_strs uris = browser_selected_uris(), paths = {0};
    for (int i = 0; i < uris.n; i++)
        if (fr_uri_local(uris.v[i])) FR_PUSH(paths, fr_strdup(fr_uri_local(uris.v[i])));
    int k = (int)ceilf(plat_scale());
    Image chip = drag_chip(it, paths.n, k < 1 ? 1 : k);
    /* the release goes to the drop, so it must not click the row */
    ui.active = 0;
    plat_drag(&paths, chip.data, chip.width, chip.height, k < 1 ? 1 : k);
    UnloadImage(chip);
    fr_strs_free(&uris);
    fr_strs_free(&paths);
    ui.dirty = 1;
}
