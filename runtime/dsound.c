/* DirectSound (DSOUND.dll, by ordinal: #1 DirectSoundCreate, #6 DirectSoundEnumerateA)
   mixed in software into one SDL3 audio stream. Buffer memory lives in guest memory, so
   Lock hands the game direct pointers. */
#include "rt.h"
#include <SDL3/SDL.h>
#include <pthread.h>
#include <math.h>

#define K(name) static uint32_t name(CPU *c, const uint32_t *a)
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_BUFFERLOST 0x88780096u
static int out_rate = 48000;   /* the output device's own rate (no second resampling by the system) */

typedef struct Buf {
    bool primary, playing, looping;
    uint32_t mem, size;               /* guest address and size of the sample data */
    uint32_t rate, channels, bits, align;
    double pos;                       /* play position in frames */
    int32_t volume, pan;              /* hundredths of a dB */
    uint32_t refs;
    void *owner;                      /* the IDirectSound object: releasing it kills its buffers */
} Buf;

#define NBUF 512
static Buf *bufs[NBUF];
static pthread_mutex_t mix_lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioStream *stream;
static uint32_t vt_ds, vt_buf;
static int32_t master_volume;          /* the primary buffer's volume */

/* debug: NFS_ADEBUG=<file> logs cursor/lock/mix events with timestamps (ms) */
static FILE *adbg;
static void alog(const char *fmt, uint32_t x, uint32_t y, uint32_t z) {
    static bool tried;
    if (!tried) { tried = true; const char *f = getenv("NFS_ADEBUG"); if (f) adbg = fopen(f, "w"); }
    if (!adbg) return;
    fprintf(adbg, "%.3f ", clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6);
    fprintf(adbg, fmt, x, y, z);
    fputc('\n', adbg);
}
static float db_gain(int32_t v) { return v <= -10000 ? 0.0f : powf(10.0f, v / 2000.0f); }

static float sample(Buf *b, uint32_t frame, int ch) {
    uint32_t off = frame * b->align + (b->channels > 1 ? ch : 0) * (b->bits / 8);
    if (b->bits == 16) return (int16_t)rd16(b->mem + off) / 32768.0f;
    return ((int)MEM[b->mem + off] - 128) / 128.0f;
}

static inline float cubic(float y0, float y1, float y2, float y3, float t) {
    float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3, c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + y1;
}
static void SDLCALL mix(void *ud, SDL_AudioStream *s, int additional, int total) {
    int frames = additional / (int)(2 * sizeof(float));
    if (frames <= 0) return;
    alog("mix %u total %u", frames, total, 0);
    float *out = SDL_calloc(frames * 2, sizeof(float));
    pthread_mutex_lock(&mix_lock);
    float master = db_gain(master_volume);
    for (int i = 0; i < NBUF; i++) {
        Buf *b = bufs[i];
        if (!b || b->primary || !b->playing || !b->size || !b->align) continue;
        uint32_t nframes = b->size / b->align;
        double step = (double)b->rate / out_rate;
        float g = db_gain(b->volume) * master;
        float gl = g * (b->pan > 0 ? db_gain(-b->pan) : 1.0f), gr = g * (b->pan < 0 ? db_gain(b->pan) : 1.0f);
        for (int f = 0; f < frames; f++) {
            uint32_t fi = (uint32_t)b->pos;
            if (fi >= nframes) {
                if (b->looping) { b->pos -= nframes; fi = (uint32_t)b->pos; if (fi >= nframes) fi = 0, b->pos = 0; }
                else { b->playing = false; b->pos = 0; break; }
            }
            /* 4-point cubic (Catmull-Rom/Hermite) interpolation; neighbours wrap for looping buffers */
            uint32_t fp = fi > 0 ? fi - 1 : (b->looping ? nframes - 1 : 0);
            uint32_t fn = fi + 1 < nframes ? fi + 1 : (b->looping ? 0 : fi);
            uint32_t fn2 = fn + 1 < nframes ? fn + 1 : (b->looping ? (fn + 1) % nframes : fn);
            float t = (float)(b->pos - fi);
            float l = cubic(sample(b, fp, 0), sample(b, fi, 0), sample(b, fn, 0), sample(b, fn2, 0), t), r = l;
            if (b->channels > 1) r = cubic(sample(b, fp, 1), sample(b, fi, 1), sample(b, fn, 1), sample(b, fn2, 1), t);
            out[2 * f] += l * gl; out[2 * f + 1] += r * gr;
            b->pos += step;
        }
    }
    pthread_mutex_unlock(&mix_lock);
    for (int f = 0; f < frames * 2; f++) out[f] = out[f] > 1.0f ? 1.0f : out[f] < -1.0f ? -1.0f : out[f];
    SDL_PutAudioStreamData(s, out, frames * 2 * sizeof(float));
    /* debug: NFS_WAV=<file> records the mixed output (raw float stereo at out_rate) */
    static FILE *wav; static bool wav_tried;
    if (!wav_tried) { wav_tried = true; const char *w = getenv("NFS_WAV"); if (w) wav = fopen(w, "wb"); }
    if (wav) fwrite(out, sizeof(float), frames * 2, wav);
    SDL_free(out);
}

static bool audio_open(void) {
    if (stream) return true;
    SDL_AudioSpec dev;
    if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, NULL) && dev.freq >= 22050 && dev.freq <= 192000) out_rate = dev.freq;
    LOG("audio: mixing at %d Hz", out_rate);
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, out_rate};
    /* small device buffer: the game streams into a ring and paces itself by the play cursor */
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");
    stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, mix, NULL);
    if (!stream) { LOG("audio: %s", SDL_GetError()); return false; }
    SDL_ResumeAudioStreamDevice(stream);
    return true;
}

static Buf *buf(uint32_t this) { return com_host(this); }
static uint32_t write_lead(Buf *b) {
    uint32_t l = (b->rate * b->align / 10) & ~(b->align - 1);
    return l < b->size / 2 ? l : (b->size / 2) & ~(b->align - 1);
}
static void set_format(Buf *b, uint32_t wfx) {
    b->channels = rd16(wfx + 2); b->rate = rd32(wfx + 4); b->align = rd16(wfx + 12); b->bits = rd16(wfx + 14);
    if (!b->channels) b->channels = 1;
    if (!b->align) b->align = b->channels * b->bits / 8;
}

/* ---- IDirectSound ---- */
K(AddRef) { return 1; }
typedef struct DSDev { uint32_t refs; } DSDev;
K(AddRef_ds) { return ++((DSDev *)com_host(a[0]))->refs; }
K(Release_ds) {
    DSDev *d = com_host(a[0]);
    if (d->refs && --d->refs) return d->refs;
    /* like DirectSound: the device going away stops and frees all of its buffers */
    pthread_mutex_lock(&mix_lock);
    for (int i = 0; i < NBUF; i++)
        if (bufs[i] && bufs[i]->owner == d) { bufs[i]->playing = false; bufs[i] = NULL; }
    pthread_mutex_unlock(&mix_lock);
    TRACE("DirectSound released: its buffers stopped");
    return 0;
}
K(QI_ds) { wr32(a[2], 0); return E_NOINTERFACE; }
K(CreateSoundBuffer) {   /* (this, desc, ppbuf, outer) */
    uint32_t d = a[1], flags = rd32(d + 4);
    Buf *b = calloc(1, sizeof *b);
    b->refs = 1; b->owner = com_host(a[0]);
    if (flags & 1) {   /* DSBCAPS_PRIMARYBUFFER */
        b->primary = true; b->rate = 22050; b->channels = 2; b->bits = 16; b->align = 4;
    } else {
        if (!rd32(d + 16) || !rd32(d + 8)) { free(b); return DSERR_INVALIDPARAM; }
        set_format(b, rd32(d + 16));
        b->size = rd32(d + 8);
        b->mem = gheap_alloc(b->size, true);
        if (b->bits == 8) memset(MEM + b->mem, 0x80, b->size);
    }
    pthread_mutex_lock(&mix_lock);
    int i;
    for (i = 0; i < NBUF && bufs[i]; i++) {}
    if (i == NBUF) fatal("too many sound buffers");
    bufs[i] = b;
    pthread_mutex_unlock(&mix_lock);
    TRACE("CreateSoundBuffer flags=%#x %u bytes %uHz %uch %ubit", flags, b->size, b->rate, b->channels, b->bits);
    {   /* each buffer kind once in the log */
        static uint32_t seen[64]; static int ns; uint32_t key = (flags & 0xffff) ^ (b->rate << 8) ^ (b->channels << 28) ^ (b->bits << 24);
        int k; for (k = 0; k < ns && seen[k] != key; k++) {}
        if (k == ns && ns < 64) { seen[ns++] = key; LOG("sound buffer kind: flags=%#x %uHz %uch %ubit (called from %#x)", flags, b->rate, b->channels, b->bits, rd32(c->r[ESP])); }
    }
    wr32(a[2], com_new(vt_buf, b));
    return COM_OK;
}
K(GetCaps_ds) {
    uint32_t p = a[1];
    memset(MEM + p + 4, 0, rd32(p) > 4 ? rd32(p) - 4 : 0);
    wr32(p + 4, 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x100 | 0x400 | 0x800);   /* continuous rate, mono/stereo, 8/16 bit */
    wr32(p + 8, 4000); wr32(p + 12, 100000);
    wr32(p + 16, 1);
    wr32(p + 20, 64); wr32(p + 24, 64); wr32(p + 28, 64);
    return COM_OK;
}
K(DuplicateSoundBuffer) {   /* (this, orig, ppdup): shares the sample memory */
    Buf *o = buf(a[1]), *b = calloc(1, sizeof *b);
    *b = *o;
    b->playing = false; b->pos = 0; b->refs = 1;
    pthread_mutex_lock(&mix_lock);
    int i;
    for (i = 0; i < NBUF && bufs[i]; i++) {}
    if (i == NBUF) fatal("too many sound buffers");
    bufs[i] = b;
    pthread_mutex_unlock(&mix_lock);
    wr32(a[2], com_new(vt_buf, b));
    return COM_OK;
}
K(SetCooperativeLevel) { return COM_OK; }
K(Compact) { return COM_OK; }
K(GetSpeakerConfig) { wr32(a[1], 4); return COM_OK; }   /* DSSPEAKER_STEREO */
K(SetSpeakerConfig) { return COM_OK; }
K(Initialize_ds) { return COM_OK; }

/* ---- IDirectSoundBuffer ---- */
K(QI_buf) { wr32(a[2], 0); return E_NOINTERFACE; }
K(Release_buf) {
    Buf *b = buf(a[0]);
    pthread_mutex_lock(&mix_lock);
    uint32_t r = --b->refs;
    if (!r) {
        b->playing = false;
        for (int i = 0; i < NBUF; i++) if (bufs[i] == b) bufs[i] = NULL;
    }
    pthread_mutex_unlock(&mix_lock);
    return r;   /* the record and sample memory are kept: other duplicates may share it */
}
K(AddRef_buf) { return ++buf(a[0])->refs; }
K(GetCaps_buf) {
    Buf *b = buf(a[0]);
    wr32(a[1] + 4, b->primary ? 1 : 0xe0); wr32(a[1] + 8, b->size); wr32(a[1] + 12, 0); wr32(a[1] + 16, 0);
    return COM_OK;
}
K(GetCurrentPosition) {
    Buf *b = buf(a[0]);
    pthread_mutex_lock(&mix_lock);
    uint32_t play = b->primary || !b->size ? 0 : ((uint32_t)b->pos * b->align) % b->size;
    /* The game reads only the write cursor, writes a little past it and then sleeps 50 ms:
       the write cursor must lead the play cursor by more than that (100 ms) or it underruns. */
    uint32_t wr = b->size ? (play + write_lead(b)) % b->size : 0;
    pthread_mutex_unlock(&mix_lock);
    if (a[1]) wr32(a[1], play);
    if (a[2]) wr32(a[2], wr);
    if (!b->primary) alog("pos play %u write %u", play, wr, 0);
    return COM_OK;
}
K(GetFormat) {
    Buf *b = buf(a[0]);
    if (a[1]) {
        uint32_t p = a[1];
        wr16(p, 1); wr16(p + 2, b->channels); wr32(p + 4, b->rate); wr32(p + 8, b->rate * b->align);
        wr16(p + 12, b->align); wr16(p + 14, b->bits);
        if (a[2] >= 18) wr16(p + 16, 0);
    }
    if (a[3]) wr32(a[3], 18);
    return COM_OK;
}
K(GetVolume) { wr32(a[1], buf(a[0])->volume); return COM_OK; }
K(GetPan) { wr32(a[1], buf(a[0])->pan); return COM_OK; }
K(GetFrequency) { wr32(a[1], buf(a[0])->rate); return COM_OK; }
K(GetStatus) {
    Buf *b = buf(a[0]);
    wr32(a[1], (b->playing ? 1 : 0) | (b->playing && b->looping ? 4 : 0));
    return COM_OK;
}
K(Initialize_buf) { return COM_OK; }
K(Lock) {   /* (this, offset, bytes, p1, n1, p2, n2, flags) */
    Buf *b = buf(a[0]);
    if (b->primary || !b->size) return DSERR_INVALIDPARAM;
    uint32_t off = a[1], n = a[2];
    if (a[7] & 1) { uint32_t w; pthread_mutex_lock(&mix_lock); w = ((uint32_t)b->pos * b->align + write_lead(b)) % b->size; pthread_mutex_unlock(&mix_lock); off = w; }   /* FROMWRITECURSOR */
    if (a[7] & 2) n = b->size;   /* ENTIREBUFFER */
    off %= b->size;
    if (n > b->size) n = b->size;
    uint32_t first = n < b->size - off ? n : b->size - off;
    wr32(a[3], b->mem + off); wr32(a[4], first);
    alog("lock off %u n %u flags %u", off, n, a[7]);
    if (a[5]) wr32(a[5], n > first ? b->mem : 0);
    if (a[6]) wr32(a[6], n - first);
    return COM_OK;
}
K(Unlock) { return COM_OK; }
K(Play) {
    Buf *b = buf(a[0]);
    if (b->primary) { audio_open(); return COM_OK; }
    if (!audio_open()) return COM_OK;
    pthread_mutex_lock(&mix_lock);
    b->playing = true; b->looping = a[3] & 1;
    pthread_mutex_unlock(&mix_lock);
    return COM_OK;
}
K(SetCurrentPosition) {
    Buf *b = buf(a[0]);
    pthread_mutex_lock(&mix_lock);
    if (b->align) b->pos = (a[1] % (b->size ? b->size : 1)) / b->align;
    pthread_mutex_unlock(&mix_lock);
    return COM_OK;
}
K(SetFormat) { Buf *b = buf(a[0]); if (b->primary) set_format(b, a[1]); return COM_OK; }
K(SetVolume) {
    Buf *b = buf(a[0]);
    int32_t v = (int32_t)a[1];
    if (b->primary) master_volume = v; else b->volume = v;
    return COM_OK;
}
K(SetPan) { buf(a[0])->pan = (int32_t)a[1]; return COM_OK; }
K(SetFrequency) { Buf *b = buf(a[0]); if (a[1]) b->rate = a[1]; return COM_OK; }
K(Stop) {
    Buf *b = buf(a[0]);
    pthread_mutex_lock(&mix_lock);
    b->playing = false;
    pthread_mutex_unlock(&mix_lock);
    return COM_OK;
}
K(Restore) { return COM_OK; }

static const ComM DS[] = {
    {"QueryInterface", QI_ds, 3}, {"AddRef", AddRef_ds, 1}, {"Release", Release_ds, 1},
    {"CreateSoundBuffer", CreateSoundBuffer, 4}, {"GetCaps", GetCaps_ds, 2},
    {"DuplicateSoundBuffer", DuplicateSoundBuffer, 3}, {"SetCooperativeLevel", SetCooperativeLevel, 3},
    {"Compact", Compact, 1}, {"GetSpeakerConfig", GetSpeakerConfig, 2}, {"SetSpeakerConfig", SetSpeakerConfig, 2},
    {"Initialize", Initialize_ds, 2},
};
static const ComM DSB[] = {
    {"QueryInterface", QI_buf, 3}, {"AddRef", AddRef_buf, 1}, {"Release", Release_buf, 1},
    {"GetCaps", GetCaps_buf, 2}, {"GetCurrentPosition", GetCurrentPosition, 3}, {"GetFormat", GetFormat, 4},
    {"GetVolume", GetVolume, 2}, {"GetPan", GetPan, 2}, {"GetFrequency", GetFrequency, 2},
    {"GetStatus", GetStatus, 2}, {"Initialize", Initialize_buf, 3}, {"Lock", Lock, 8}, {"Play", Play, 4},
    {"SetCurrentPosition", SetCurrentPosition, 2}, {"SetFormat", SetFormat, 2}, {"SetVolume", SetVolume, 2},
    {"SetPan", SetPan, 2}, {"SetFrequency", SetFrequency, 2}, {"Stop", Stop, 1}, {"Unlock", Unlock, 5},
    {"Restore", Restore, 1},
};

K(DirectSoundCreate) {   /* (guid, lplpDS, outer) */
    if (!vt_ds) { vt_ds = com_vtbl("IDirectSound", DS, 11); vt_buf = com_vtbl("IDirectSoundBuffer", DSB, 21); }
    DSDev *d = calloc(1, sizeof *d); d->refs = 1;
    wr32(a[1], com_new(vt_ds, d));
    TRACE("DirectSoundCreate");
    return COM_OK;
}
K(DirectSoundEnumerateA) {   /* (callback, ctx): the default device */
    uint32_t desc = host_strdup("Primary Sound Driver"), mod = host_strdup("");
    uint32_t args[4] = {0, desc, mod, a[1]};
    call_guest(c, a[0], 4, args);
    return COM_OK;
}
static const Import T[] = {
    {"dsound", "#1", DirectSoundCreate, 3, false},
    {"dsound", "#6", DirectSoundEnumerateA, 2, false},
};
void dsound_init(void) { register_imports(T, 2); }
