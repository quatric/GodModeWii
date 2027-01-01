/*
 * Printing to a network printer (libwiiinput): pictures, text files and PDFs.
 * A printer that reads PDF gets the file as it is; others get the document's
 * text and then its pictures, as the PDF reader finds them.
 */
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <input_printer.h>

#include "app.h"
#include "arcfs.h"
#include "ftp.h"
#include "media.h"
#include "print.h"
#include "ui.h"
#include "vfs.h"

extern u8 console_font_8x16[];

#define TEXT_MAX    (1024 * 1024) /* of one file, for printing */
#define IMAGES_MAX  200
#define TEXT_PAGES  200

static PRN_Dialog dlg; /* found printers and settings last until exit */
static bool dlg_used;

typedef struct {
    char *text; /* ASCII, lines ending in \n */
    u32 len;
    u32 *lines; /* offset of each printed line */
    u32 nlines;
    int cols, rows, scale, margin; /* for the page size in hand */
    int text_pages;
    char (*img)[VFS_PATH_MAX];
    int nimg;
    u8 *rgba; /* the picture of page rgba_page */
    int rgba_w, rgba_h, rgba_page;
    int w, h; /* page size in pixels */
} job_t;

static bool has_ext(const char *name, const char *list)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    size_t n = strlen(dot + 1);
    for (const char *p = list; *p;) {
        const char *e = strchr(p, ' ');
        size_t k = e ? (size_t)(e - p) : strlen(p);
        if (k == n && !strncasecmp(p, dot + 1, n)) return true;
        p += k + (e != NULL);
    }
    return false;
}

#define PICTURES "png jpg jpeg gif webp bmp tga psd tpl"

static u8 *read_all(const char *path, u32 max, u32 *len)
{
    vfs_file f;
    *len = 0;
    if (!vfs_open_read(&f, path)) return NULL;
    u32 n = f.size > max ? max : (u32)f.size, got = 0;
    u8 *b = memalign(32, (n + 32) & ~31u);
    while (b && got < n) {
        s32 r = vfs_read(&f, b + got, n - got > 0x8000 ? 0x8000 : n - got);
        if (r <= 0) break;
        got += r;
    }
    vfs_close(&f);
    if (b) b[got] = 0;
    *len = got;
    return b;
}

/* the console font is ASCII: other characters lose their accents */
static bool load_text(job_t *j, const char *path)
{
    u32 n;
    u8 *raw = read_all(path, TEXT_MAX, &n);
    if (!raw) return false;
    if (memchr(raw, 0, n > 4096 ? 4096 : n)) {
        free(raw);
        return false;
    }
    j->text = malloc(n * 4 + 2);
    if (j->text) {
        char *out = j->text;
        for (char *line = (char *)raw, *end = (char *)raw + n; line < end;) {
            char *nl = memchr(line, '\n', end - line);
            if (!nl) nl = end;
            char in[512], plain[512];
            u32 k = 0;
            for (char *p = line; p < nl && k < sizeof(in) - 5; p++) {
                if (*p == '\t')
                    do
                        in[k++] = ' ';
                    while (k % 4);
                else if (*p != '\r')
                    in[k++] = *p;
                /* a very long line goes on in the next round */
                if (k >= sizeof(in) - 5 && p + 1 < nl && (p[1] & 0xC0) != 0x80) nl = p;
            }
            in[k] = 0;
            ui_ascii(plain, sizeof(plain), in);
            out += sprintf(out, "%s\n", plain);
            line = nl < end && *nl == '\n' ? nl + 1 : nl + (nl == end);
        }
        j->len = out - j->text;
    }
    free(raw);
    return j->text != NULL;
}

/* wraps the text for the page size and counts the pages */
static void lay_out(job_t *j)
{
    PRN_DialogPageSize(&dlg, &j->w, &j->h);
    int dpi = j->w / 8;
    j->scale = dpi >= 300 ? 3 : 2;
    j->margin = dpi / 2;
    j->cols = (j->w - 2 * j->margin) / (8 * j->scale);
    j->rows = (j->h - 2 * j->margin) / (16 * j->scale);
    j->nlines = 0;
    free(j->lines);
    j->lines = NULL;
    j->text_pages = 0;
    if (j->text) {
        u32 max = TEXT_PAGES * j->rows;
        j->lines = malloc(max * sizeof(*j->lines));
        for (u32 i = 0; j->lines && i < j->len && j->nlines < max;) {
            j->lines[j->nlines++] = i;
            u32 k = 0;
            while (i < j->len && j->text[i] != '\n' && k < (u32)j->cols)
                i++, k++;
            if (i < j->len && j->text[i] == '\n') i++;
        }
        j->text_pages = j->nlines ? (j->nlines + j->rows - 1) / j->rows : 1;
    }
    dlg.pages = j->text_pages + j->nimg;
    if (dlg.pages < 1) dlg.pages = 1;
}

static void text_row(const job_t *j, int page, int y, u8 *rgb, int width)
{
    int ch = 16 * j->scale, cw = 8 * j->scale;
    if (y < j->margin) return;
    int row = (y - j->margin) / ch, sub = (y - j->margin) % ch / j->scale;
    u32 line = (u32)page * j->rows + row;
    if (row >= j->rows || line >= j->nlines) return;
    const char *s = j->text + j->lines[line];
    for (int c = 0; c < j->cols && s + c < j->text + j->len && s[c] != '\n'; c++) {
        u8 bits = console_font_8x16[(u8)s[c] * 16 + sub];
        for (int x = 0; x < cw; x++) {
            int px = j->margin + c * cw + x;
            if ((bits & (0x80 >> (x / j->scale))) && px < width) memset(rgb + px * 3, 0, 3);
        }
    }
}

/* one picture a page, as large as fits; a wide one is turned to use the sheet */
static void picture_row(job_t *j, int y, u8 *rgb, int width)
{
    bool turn = j->rgba_w > j->rgba_h && j->w < j->h;
    int sw = turn ? j->rgba_h : j->rgba_w, sh = turn ? j->rgba_w : j->rgba_h;
    int m = j->w / 34; /* a quarter inch */
    float k = (float)(j->w - 2 * m) / sw, k2 = (float)(j->h - 2 * m) / sh;
    if (k2 < k) k = k2;
    int dw = (int)(sw * k), dh = (int)(sh * k), x0 = (j->w - dw) / 2, y0 = (j->h - dh) / 2;
    if (y < y0 || y >= y0 + dh) return;
    float v = (y - y0 + 0.5f) / k - 0.5f;
    for (int x = 0; x < dw && x0 + x < width; x++) {
        float u = (x + 0.5f) / k - 0.5f;
        float fx = turn ? v : u, fy = turn ? j->rgba_h - 1 - u : v;
        if (fx < 0) fx = 0;
        if (fy < 0) fy = 0;
        if (fx > j->rgba_w - 1) fx = j->rgba_w - 1;
        if (fy > j->rgba_h - 1) fy = j->rgba_h - 1;
        int ix = (int)fx, iy = (int)fy;
        int ix1 = ix + 1 < j->rgba_w ? ix + 1 : ix, iy1 = iy + 1 < j->rgba_h ? iy + 1 : iy;
        int ax = (int)((fx - ix) * 256), ay = (int)((fy - iy) * 256);
        const u8 *a = j->rgba + (iy * j->rgba_w + ix) * 4, *b = j->rgba + (iy * j->rgba_w + ix1) * 4;
        const u8 *c = j->rgba + (iy1 * j->rgba_w + ix) * 4, *d = j->rgba + (iy1 * j->rgba_w + ix1) * 4;
        int alpha = a[3];
        u8 *out = rgb + (x0 + x) * 3;
        for (int i = 0; i < 3; i++) {
            int top = a[i] * (256 - ax) + b[i] * ax, bottom = c[i] * (256 - ax) + d[i] * ax;
            int value = (top * (256 - ay) + bottom * ay) >> 16;
            out[i] = (u8)((value * alpha + 255 * (255 - alpha)) / 255); /* onto white paper */
        }
    }
}

static int page_row(void *user, int page, int y, u8 *rgb, int width)
{
    job_t *j = user;
    memset(rgb, 255, (size_t)width * 3);
    if (!(y & 63)) ui_busy_tick();
    if (page < j->text_pages) {
        text_row(j, page, y, rgb, width);
        return 0;
    }
    if (page - j->text_pages >= j->nimg) return 0;
    if (j->rgba_page != page) {
        free(j->rgba);
        j->rgba = image_load_rgba(j->img[page - j->text_pages], &j->rgba_w, &j->rgba_h);
        j->rgba_page = page;
    }
    if (!j->rgba) return 1;
    picture_row(j, y, rgb, width);
    return 0;
}

/* the text and pictures the PDF reader finds, as paths inside the file */
static void load_pdf_parts(job_t *j, const char *path)
{
    char dir[VFS_PATH_MAX], name[VFS_PATH_MAX];
    vfs_entry *list = NULL;
    int n = 0;
    snprintf(dir, sizeof(dir), "%s|", path);
    if (!arcfs_list(dir, &list, &n)) return;
    j->img = malloc(IMAGES_MAX * sizeof(*j->img));
    for (int i = 0; i < n; i++) {
        if ((size_t)snprintf(name, sizeof(name), "%s|/%s", path, list[i].name) >= sizeof(name)) continue;
        if (!strcasecmp(list[i].name, "text.txt"))
            load_text(j, name);
        else if (j->img && j->nimg < IMAGES_MAX && has_ext(name, PICTURES))
            strcpy(j->img[j->nimg++], name);
    }
    free(list);
}

static int pdf_read(void *user, void *buf, int cap)
{
    static u8 chunk[4096] ATTRIBUTE_ALIGN(32);
    s32 r = vfs_read(user, chunk, cap > (int)sizeof(chunk) ? (int)sizeof(chunk) : cap);
    if (r > 0) memcpy(buf, chunk, r);
    ui_busy_tick();
    return r;
}

static int send_pdf(const char *path)
{
    vfs_file f;
    if (!vfs_open_read(&f, path)) return PRN_ERR_RENDER;
    int err = PRN_SendFile(&dlg.printers[dlg.sel], &dlg.options, "application/pdf", pdf_read, &f);
    vfs_close(&f);
    return err;
}

static void search(void)
{
    ui_splash("Looking for printers...");
    if (PRN_DialogSearch(&dlg, 4000) <= 0)
        ui_message("PRINT", C_YELLOW, "No printer found. Add one by its IP address.");
}

void print_file(const char *path)
{
    job_t j = {0};
    bool pdf = has_ext(path, "pdf"), picture = has_ext(path, PICTURES);
    j.rgba_page = -1;

    if (picture) {
        j.img = malloc(sizeof(*j.img));
        if (!j.img) return;
        snprintf(j.img[0], sizeof(j.img[0]), "%s", path);
        j.nimg = 1;
    } else if (pdf) {
        ui_splash("Reading the PDF...");
        load_pdf_parts(&j, path);
    } else if (!load_text(&j, path)) {
        ui_message("PRINT", C_YELLOW, "Only pictures, PDFs and text files can be printed.");
        return;
    }
    if (!ftp_net_start()) goto done;

    if (!dlg_used) {
        PRN_DialogInit(&dlg, 1, 0);
        dlg_used = true;
    }
    dlg.page = 0;
    dlg.current_only = 0;
    if (!dlg.count) search();

    int at = PRN_ITEMS;
    for (;;) {
        static const char *const extra[] = {"Print", "Add printer by IP address", "Search again"};
        char line[PRN_ITEMS][96];
        const char *items[PRN_ITEMS + 3];
        lay_out(&j);
        bool direct = pdf && dlg.count && (dlg.printers[dlg.sel].formats & PRN_FMT_PDF);
        for (int i = 0; i < PRN_ITEMS; i++) {
            PRN_DialogText(&dlg, i, line[i], sizeof(line[i]));
            if (direct && i == PRN_ITEM_PAGES) snprintf(line[i], sizeof(line[i]), "Pages: the whole PDF");
            items[i] = line[i];
        }
        for (int i = 0; i < 3; i++)
            items[PRN_ITEMS + i] = extra[i];

        int r = ui_menu("PRINT", items, NULL, PRN_ITEMS + 3, at);
        if (r < 0) break;
        at = r;
        if (r < PRN_ITEMS)
            PRN_DialogChange(&dlg, r, 1);
        else if (r == PRN_ITEMS + 1) {
            char ip[32] = "";
            if (ui_text_input("Printer IP address", ip, sizeof(ip) - 1) && ip[0] &&
                PRN_DialogAdd(&dlg, ip) != PRN_OK)
                ui_message("PRINT", C_RED, "Type an address like 192.168.1.20");
        } else if (r == PRN_ITEMS + 2) {
            dlg.count = dlg.sel = 0;
            search();
        } else if (!dlg.count) {
            ui_message("PRINT", C_YELLOW, "Choose a printer first.");
        } else if (!direct && !j.text && !j.nimg) {
            ui_message("PRINT", C_YELLOW,
                       "This PDF has no text or pictures to print, and the printer doesn't read PDF files.");
        } else {
            if (pdf && !direct && !ui_confirm("PRINT", C_YELLOW,
                                              "This printer doesn't read PDF files. Print the PDF's text and pictures "
                                              "instead? The layout will differ."))
                continue;
            ui_saver_inhibit(true);
            ui_busy_begin("Printing");
            int err = direct ? send_pdf(path) : PRN_DialogPrint(&dlg, page_row, &j);
            ui_busy_end();
            ui_saver_inhibit(false);
            ui_message("PRINT", err ? C_RED : C_GREEN, PRN_ErrorText(err));
            if (!err) break;
        }
    }
done:
    free(j.text);
    free(j.lines);
    free(j.img);
    free(j.rgba);
}
