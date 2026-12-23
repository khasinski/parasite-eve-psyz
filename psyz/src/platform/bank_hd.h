/* HD pictures for areas of the extra texture banks (Psyz_GpuSetExtraTextureHd).
 * They live in the last BANK_HD_ROWS rows of the shared HD atlas, in columns
 * one 512 pixel picture wide, in both of its halves: these pictures need no
 * reference colours, since nothing but the application changes a bank. The rows
 * are taken when the first picture is set and stay out of the room atlases'
 * reach, so a room's reset leaves these pictures alone. */
#ifndef PSYZ_BANK_HD_H
#define PSYZ_BANK_HD_H
#define BANK_HD_ROWS 16u
#define BANK_HD_ROW0 (HD_ATLAS_ROWS - BANK_HD_ROWS)
#define BANK_HD_COLUMN_W 516u /* 512 and a 2 pixel gutter on each side */
#define BANK_HD_COLUMN_H (BANK_HD_ROWS * 68u)
#define BANK_HD_COLUMNS (HD_ATLAS_WIDTH / BANK_HD_COLUMN_W)
#define BANK_HD_MAX (BANK_HD_COLUMNS * 2u)
typedef struct {
    int id;               /* 0: free */
    int bank, x, y, w, h; /* halfwords and rows of the bank */
    unsigned clut;
    unsigned half, column, columns; /* where it is in the atlas */
    unsigned width, height;         /* pixels */
} BankHd;
static BankHd bank_hd[BANK_HD_MAX];
static unsigned bank_hd_count;
static int bank_hd_last_id;
static bool bank_hd_reserved, bank_hd_waiting;

/* Rows of the shared atlas the room and character pictures may use. */
static unsigned SpriteAtlasRows(void) {
    unsigned rows = HD_ATLAS_ROWS;
    if (page_hd.reserved)
        rows = PAGE_HD_ROW0;
    if ((bank_hd_reserved || bank_hd_waiting) && rows > BANK_HD_ROW0)
        rows = BANK_HD_ROW0;
    return rows;
}

/* Columns left of the HD page's corner, which reaches into these rows. */
static unsigned BankHdColumns(void) {
    return page_hd.reserved ? PAGE_HD_COL0 * 68u / BANK_HD_COLUMN_W
                            : BANK_HD_COLUMNS;
}

static bool BankHdColumnsUsed(unsigned half, unsigned first, unsigned count) {
    for (unsigned i = 0; i < BANK_HD_MAX; ++i)
        if (bank_hd[i].id && bank_hd[i].half == half &&
            bank_hd[i].column < first + count &&
            first < bank_hd[i].column + bank_hd[i].columns)
            return true;
    return false;
}

/* The HD page's corner is free of these pictures. */
static bool BankHdLeavesPageCorner(void) {
    const unsigned first = PAGE_HD_COL0 * 68u / BANK_HD_COLUMN_W;
    return !BankHdColumnsUsed(0, first, BANK_HD_COLUMNS - first) &&
           !BankHdColumnsUsed(1, first, BANK_HD_COLUMNS - first);
}

static void BankHdDrop(BankHd* hd) {
    *hd = (BankHd){0};
    --bank_hd_count;
}

/* The bank's pixels there change: the pictures of what was there go. */
static void BankHdChanged(int bank, int x, int y, int w, int h) {
    for (unsigned i = 0; bank_hd_count && i < BANK_HD_MAX; ++i) {
        BankHd* hd = &bank_hd[i];
        if (!hd->id || hd->bank != bank)
            continue;
        const int clut_x = (int)(hd->clut & 63u) * 16,
                  clut_y = (int)(hd->clut >> 6);
        if ((hd->x < x + w && x < hd->x + hd->w && hd->y < y + h &&
             y < hd->y + hd->h) ||
            (hd->clut != PSYZ_EXTRA_HD_ANY_CLUT && clut_y >= y &&
             clut_y < y + h && clut_x >= x && clut_x < x + w))
            BankHdDrop(hd);
    }
}

static void BankHdQuit(void) {
    memset(bank_hd, 0, sizeof bank_hd);
    bank_hd_count = 0;
    bank_hd_reserved = bank_hd_waiting = false;
}

int Psyz_GpuHasExtraTextureHd(int id) {
    for (unsigned i = 0; id > 0 && i < BANK_HD_MAX; ++i)
        if (bank_hd[i].id == id)
            return 1;
    return 0;
}

void Psyz_GpuReleaseExtraTextureHd(int id) {
    for (unsigned i = 0; id > 0 && i < BANK_HD_MAX; ++i)
        if (bank_hd[i].id == id) {
            /* what is queued was drawn with it */
            Psyz_GpuFlushQueued();
            if (bank_hd[i].id == id)
                BankHdDrop(&bank_hd[i]);
            return;
        }
}

int Psyz_GpuSetExtraTextureHd(
    int bank, int x, int y, int w, int h, unsigned clut, const void* rgba,
    int width, int height, int pitch) {
    if (bank < 1 || bank > PSYZ_EXTRA_BANKS || !rgba || x < 0 || y < 0 ||
        w <= 0 || h <= 0 || x > VRAM_W - w || y > VRAM_H - h ||
        (clut > 0x7fffu && clut != PSYZ_EXTRA_HD_ANY_CLUT) || width <= 0 ||
        height <= 0 || width > (int)(BANK_HD_COLUMN_W * 4u - 4u) ||
        height > (int)(BANK_HD_COLUMN_H - 4u) || pitch < width * 4)
        return -1;
    if (UseSoftwareBackend() || gpu_failed || !device ||
        !psyz_extra_texture[bank])
        return 0;
    if (!bank_hd_reserved &&
        sprite_atlas_cells > HD_ATLAS_COLUMNS * BANK_HD_ROW0) {
        /* Room pictures are there. No more go in, so their owner starts the
         * atlas over, and a later try finds the rows free. */
        bank_hd_waiting = true;
        return 0;
    }
    const unsigned aw = (unsigned)width + 4u, ah = (unsigned)height + 4u;
    const unsigned need = (aw + BANK_HD_COLUMN_W - 1u) / BANK_HD_COLUMN_W;
    BankHd* slot = NULL;
    for (unsigned i = 0; i < BANK_HD_MAX && !slot; ++i)
        if (!bank_hd[i].id)
            slot = &bank_hd[i];
    unsigned half = 0, column = 0;
    bool found = false;
    for (half = 0; half < 2u; ++half) {
        for (column = 0; column + need <= BankHdColumns(); ++column)
            if (!BankHdColumnsUsed(half, column, need)) {
                found = true;
                break;
            }
        if (found)
            break;
    }
    if (!slot || !found)
        return 0;
    SDL_GPUTexture* texture = EnsureSpriteAtlasTexture();
    if (!texture)
        return 0;
    /* A picture that was here may still be in queued draws. */
    Psyz_GpuFlushQueued();
    Draw_FlushBuffer();
    SDL_GPUTransferBufferCreateInfo info = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = aw * ah * 4u};
    SDL_GPUTransferBuffer* upload = SDL_CreateGPUTransferBuffer(device, &info);
    u8* mapped =
        upload ? (u8*)SDL_MapGPUTransferBuffer(device, upload, false) : NULL;
    if (!mapped) {
        if (upload)
            SDL_ReleaseGPUTransferBuffer(device, upload);
        return 0;
    }
    for (unsigned row = 0; row < ah; ++row) {
        const int sy = SDL_clamp((int)row - 2, 0, height - 1);
        const u8* from = (const u8*)rgba + (size_t)sy * (size_t)pitch;
        u8* to = mapped + (size_t)row * aw * 4u;
        memcpy(to + 8, from, (size_t)width * 4u);
        for (unsigned edge = 0; edge < 2u; ++edge) {
            memcpy(to + edge * 4u, from, 4);
            memcpy(to + ((size_t)width + 2u + edge) * 4u,
                   from + (size_t)(width - 1) * 4u, 4);
        }
    }
    SDL_UnmapGPUTransferBuffer(device, upload);
    SDL_GPUCommandBuffer* cmd = AcquireCmd();
    SDL_GPUCopyPass* copy = cmd ? SDL_BeginGPUCopyPass(cmd) : NULL;
    if (!copy) {
        SDL_ReleaseGPUTransferBuffer(device, upload);
        return 0;
    }
    const SDL_GPUTextureTransferInfo from = {
        .transfer_buffer = upload, .pixels_per_row = aw, .rows_per_layer = ah};
    const SDL_GPUTextureRegion to = {
        .texture = texture,
        .x = column * BANK_HD_COLUMN_W,
        .y = BANK_HD_ROW0 * 68u + half * HD_ATLAS_HEIGHT / 2u,
        .w = aw,
        .h = ah,
        .d = 1};
    SDL_UploadToGPUTexture(copy, &from, &to, false);
    SDL_EndGPUCopyPass(copy);
    SDL_ReleaseGPUTransferBuffer(device, upload);
    bank_hd_reserved = true;
    bank_hd_last_id = bank_hd_last_id == INT32_MAX ? 1 : bank_hd_last_id + 1;
    *slot = (BankHd){
        bank_hd_last_id,
        bank,
        x,
        y,
        w,
        h,
        clut,
        half,
        column,
        need,
        (unsigned)width,
        (unsigned)height};
    ++bank_hd_count;
    return slot->id;
}

/* A polygon from a bank: when one picture holds every corner's texel, each
 * corner samples the picture there (mode 5: the picture's colour, and the
 * native texel's transparency and blending). */
static void BankHdApply(Vertex* v, unsigned n, unsigned page, unsigned clut) {
    if (!bank_hd_count || !scaled_vram_render || internal_res <= 1 ||
        cur_twin != TWIN_PACK(255, 255, 0, 0))
        return;
    const int bank = (int)((page & PSYZ_TPAGE_BANK_MASK) >> 9);
    const unsigned depth = (page >> 7) & 3u;
    const float texels = depth == 0 ? 4.0f : depth == 1 ? 2.0f : 1.0f;
    const float left = (float)((page & 15u) * 64u),
                top = (float)(((page >> 4) & 1u) * 256u);
    /* a picture for the face's own palette goes before one for any */
    for (unsigned at_i = 0; at_i < BANK_HD_MAX * 2u; ++at_i) {
        const BankHd* hd = &bank_hd[at_i % BANK_HD_MAX];
        const bool any = hd->clut == PSYZ_EXTRA_HD_ANY_CLUT;
        if (!hd->id || hd->bank != bank || any != (at_i >= BANK_HD_MAX) ||
            (!any && depth < 2u && hd->clut != (clut & 0x7fffu)))
            continue;
        bool inside = true;
        float at[4][2];
        for (unsigned k = 0; k < n && inside; ++k) {
            at[k][0] =
                (left + (float)v[k].u / texels - (float)hd->x) / (float)hd->w;
            at[k][1] = (top + (float)v[k].v - (float)hd->y) / (float)hd->h;
            inside = at[k][0] >= 0.0f && at[k][0] <= 1.0f && at[k][1] >= 0.0f &&
                     at[k][1] <= 1.0f;
        }
        if (!inside)
            continue;
        const float x = (float)(hd->column * BANK_HD_COLUMN_W + 2u),
                    y = (float)(BANK_HD_ROW0 * 68u +
                                hd->half * HD_ATLAS_HEIGHT / 2u + 2u);
        for (unsigned k = 0; k < n; ++k) {
            v[k].hd_uv[0] =
                (x + at[k][0] * (float)hd->width) / (float)HD_ATLAS_WIDTH;
            v[k].hd_uv[1] =
                (y + at[k][1] * (float)hd->height) / (float)HD_ATLAS_HEIGHT;
            v[k].hd_uv[2] = 5.0f;
        }
        return;
    }
}
#endif
