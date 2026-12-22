/* Read-ahead for replacement movie frames, included by sdl3_gpu.c after
 * LoadHdImage. One worker thread reads and decodes the next few files into a
 * small ring, so the game thread normally only takes a finished picture. The
 * thread starts with the first request and ends with the movie. */
#ifndef PSYZ_MOVIE_PREFETCH_H
#define PSYZ_MOVIE_PREFETCH_H

typedef enum {
    MOVIE_SLOT_EMPTY,
    MOVIE_SLOT_QUEUED,
    MOVIE_SLOT_DECODING,
    MOVIE_SLOT_DONE, /* surface is NULL when the file is missing or invalid */
} MovieSlotState;

typedef struct {
    MovieSlotState state;
    unsigned order; /* request number: the oldest is decoded or dropped first */
    SDL_Surface* surface;
    char path[1100];
} MovieSlot;

static struct {
    SDL_Thread* thread;
    SDL_Mutex* lock;
    SDL_Condition* changed;
    bool stop;
    unsigned next_order;
    /* One more than the window: a frame of the old position may still be
     * decoding after a jump. */
    MovieSlot slots[PSYZ_MOVIE_PREFETCH_MAX + 1];
    /* for the summary printed at the end of a movie */
    unsigned frames, late;
    Uint64 late_ns, slowest_ns;
} movie_prefetch;

static SDL_Surface* LoadMovieImage(const char* filename) {
    SDL_Surface* source = LoadHdImage(filename);
    if (source && (source->w <= 0 || source->w > 4096 || source->h <= 0 ||
                   source->h > 4096)) {
        SDL_DestroySurface(source);
        return NULL;
    }
    if (!source || source->format == SDL_PIXELFORMAT_RGBA32)
        return source;
    SDL_Surface* converted = SDL_ConvertSurface(source, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(source);
    return converted;
}

static MovieSlot* OldestMovieSlot(MovieSlotState state) {
    MovieSlot* oldest = NULL;
    for (unsigned i = 0; i < LENU(movie_prefetch.slots); ++i) {
        MovieSlot* slot = &movie_prefetch.slots[i];
        if (slot->state == state &&
            (!oldest || (int)(slot->order - oldest->order) < 0))
            oldest = slot;
    }
    return oldest;
}

static MovieSlot* FindMovieSlot(const char* filename) {
    for (unsigned i = 0; i < LENU(movie_prefetch.slots); ++i) {
        MovieSlot* slot = &movie_prefetch.slots[i];
        if (slot->state != MOVIE_SLOT_EMPTY && !strcmp(slot->path, filename))
            return slot;
    }
    return NULL;
}

static void EmptyMovieSlot(MovieSlot* slot) {
    SDL_DestroySurface(slot->surface);
    slot->surface = NULL;
    slot->state = MOVIE_SLOT_EMPTY;
}

static int SDLCALL MoviePrefetchThread(void* unused) {
    (void)unused;
    SDL_LockMutex(movie_prefetch.lock);
    while (!movie_prefetch.stop) {
        MovieSlot* slot = OldestMovieSlot(MOVIE_SLOT_QUEUED);
        if (!slot) {
            SDL_WaitCondition(movie_prefetch.changed, movie_prefetch.lock);
            continue;
        }
        /* Nobody else touches a slot while it is decoding. */
        slot->state = MOVIE_SLOT_DECODING;
        SDL_UnlockMutex(movie_prefetch.lock);
        SDL_Surface* surface = LoadMovieImage(slot->path);
        SDL_LockMutex(movie_prefetch.lock);
        slot->surface = surface;
        slot->state = MOVIE_SLOT_DONE;
        SDL_BroadcastCondition(movie_prefetch.changed);
    }
    SDL_UnlockMutex(movie_prefetch.lock);
    return 0;
}

/* Joins the worker (at most one decode away) and drops what it read ahead. */
static void StopMoviePrefetch(void) {
    if (movie_prefetch.thread) {
        SDL_LockMutex(movie_prefetch.lock);
        movie_prefetch.stop = true;
        SDL_BroadcastCondition(movie_prefetch.changed);
        SDL_UnlockMutex(movie_prefetch.lock);
        SDL_WaitThread(movie_prefetch.thread, NULL);
    }
    for (unsigned i = 0; i < LENU(movie_prefetch.slots); ++i)
        EmptyMovieSlot(&movie_prefetch.slots[i]);
    SDL_DestroyCondition(movie_prefetch.changed);
    SDL_DestroyMutex(movie_prefetch.lock);
    if (movie_prefetch.thread && movie_prefetch.frames)
        INFOF("replacement movie: %u frames, %u not ready in time "
              "(%.1f ms waited, longest %.1f ms)",
              movie_prefetch.frames, movie_prefetch.late,
              movie_prefetch.late_ns / 1e6, movie_prefetch.slowest_ns / 1e6);
    SDL_zero(movie_prefetch);
}

static bool StartMoviePrefetch(void) {
    if (movie_prefetch.thread)
        return true;
    if (!movie_prefetch.lock)
        movie_prefetch.lock = SDL_CreateMutex();
    if (!movie_prefetch.changed)
        movie_prefetch.changed = SDL_CreateCondition();
    if (movie_prefetch.lock && movie_prefetch.changed)
        movie_prefetch.thread =
            SDL_CreateThread(MoviePrefetchThread, "movie-prefetch", NULL);
    return movie_prefetch.thread != NULL;
}

/* The picture of `filename`, read ahead or loaded now. */
static SDL_Surface* TakeMovieImage(const char* filename) {
    const Uint64 start = SDL_GetTicksNS();
    SDL_Surface* surface = NULL;
    bool late = true, found = false;
    if (movie_prefetch.thread) {
        SDL_LockMutex(movie_prefetch.lock);
        MovieSlot* slot = FindMovieSlot(filename);
        if (slot && slot->state == MOVIE_SLOT_QUEUED) {
            EmptyMovieSlot(slot); /* the worker is behind: load it here */
        } else if (slot) {
            late = slot->state != MOVIE_SLOT_DONE;
            while (slot->state != MOVIE_SLOT_DONE)
                SDL_WaitCondition(movie_prefetch.changed, movie_prefetch.lock);
            surface = slot->surface;
            slot->surface = NULL;
            EmptyMovieSlot(slot);
            found = true;
        }
        SDL_UnlockMutex(movie_prefetch.lock);
    }
    if (!found)
        surface = LoadMovieImage(filename);
    if (surface)
        ++movie_prefetch.frames;
    if (surface && late) {
        const Uint64 elapsed = SDL_GetTicksNS() - start;
        ++movie_prefetch.late;
        movie_prefetch.late_ns += elapsed;
        movie_prefetch.slowest_ns = SDL_max(movie_prefetch.slowest_ns, elapsed);
    }
    return surface;
}

int Psyz_VideoPrefetchMovieFrame(const char* filename) {
    if (!filename || strlen(filename) >= sizeof(movie_prefetch.slots[0].path) ||
        UseSoftwareBackend() || !StartMoviePrefetch())
        return 0;
    SDL_LockMutex(movie_prefetch.lock);
    MovieSlot* slot = FindMovieSlot(filename);
    if (slot) {
        slot->order = movie_prefetch.next_order++;
    } else {
        slot = OldestMovieSlot(MOVIE_SLOT_EMPTY);
        if (!slot) {
            /* Left over from before a jump: drop the least recently asked. */
            MovieSlot* queued = OldestMovieSlot(MOVIE_SLOT_QUEUED);
            slot = OldestMovieSlot(MOVIE_SLOT_DONE);
            if (!slot || (queued && (int)(queued->order - slot->order) < 0))
                slot = queued;
        }
        if (slot) {
            EmptyMovieSlot(slot);
            SDL_strlcpy(slot->path, filename, sizeof(slot->path));
            slot->order = movie_prefetch.next_order++;
            slot->state = MOVIE_SLOT_QUEUED;
            SDL_BroadcastCondition(movie_prefetch.changed);
        }
    }
    SDL_UnlockMutex(movie_prefetch.lock);
    return slot != NULL;
}

#endif
