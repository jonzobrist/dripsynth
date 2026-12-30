// The VST3 side of drip. All the sound and every pixel come from the Blood core; this file only
// speaks the host's language: it passes on notes, parameters and time, and asks for samples.
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drip.h"
#include "files.h"
#include "inner.h"
#include "version.h"
#include "vst3_c_api.h"
#include "window.h"

#if defined(__SSE__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

#define CALL SMTG_STDMETHODCALLTYPE
#define OK Steinberg_kResultOk
#define NO Steinberg_kResultFalse
#define OF(type, field, p) ((type *)((char *)(p) - offsetof(type, field)))

typedef Steinberg_tresult Result;
typedef Steinberg_int32 i32;

enum {
    PARAMS = 74, OLD_PARAMS = 58, P_PRESET = 39,
    // These only carry MIDI controllers to the sound, so hosts hide them.
    MIDI_BEND = 100, MIDI_PEDAL, MIDI_OFF, MIDI_PROGRAM, MIDI_END,
    // Then one for each controller of each channel.
    CC_FIRST = 1000, CCS = 131, CC_END = CC_FIRST + 16 * CCS, CC_BEND = 129, CC_PROGRAM = 130,
    EARLY_PARAMS = PARAMS + (MIDI_END - MIDI_BEND), ALL_PARAMS = EARLY_PARAMS + 16 * CCS,
    // The deep values come after those. A slot counts the parameters and then all deep values.
    DEEP_FIRST = 4000, DEEP = 2208, SLOTS = PARAMS + DEEP,
    SETTINGS = 198, S_CHANNEL = 0, QUEUES = 512,
    TELEMETRY = 448, RECTS = 512, NOTES = 64, BEND = -1,
    DRUMS = 11,  // kinds of drums, each with an output of its own
    CHUNK = 512, // samples to render at once, a multiple of what the engine renders at once
    WIDTH = 1200, HEIGHT = 760,
};

static const Steinberg_TUID DRIP_ID = SMTG_INLINE_UID(0x6472E9A1, 0x51D84C0B, 0xB1D0D1A5, 0x7A5E0D01);

static bool same(const char *a, const char *b) { return memcmp(a, b, 16) == 0; }

static void wide(Steinberg_char16 *out, const char *text, int room) {
    int i = 0;
    for (; text[i] && i < room - 1; i++) out[i] = (Steinberg_char16)(unsigned char)text[i];
    out[i] = 0;
}

static float clean(double v) { return v >= 0.0 ? (v > 1.0 ? 1.0f : (float)v) : 0.0f; }

// ---- the plugin

typedef struct Drip {
    // What the host holds is a pointer to one of these.
    Steinberg_Vst_IComponentVtbl *component;
    Steinberg_Vst_IAudioProcessorVtbl *processor;
    Steinberg_Vst_IEditControllerVtbl *controller;
    Steinberg_Vst_IMidiMappingVtbl *midi;
    Steinberg_Vst_IProcessContextRequirementsVtbl *needs;
    Steinberg_Vst_IUnitInfoVtbl *units;
    atomic_uint refs;

    drip_Engine *engine;
    double rate;
    drip_Midi *ears;             // what MIDI means; only the audio thread touches it
    uint32_t moved[CCS * 16 / 32 + 1]; // controllers the host has moved so far
    uint32_t since;              // samples since the last telemetry
    int playing;                 // the number of the sound, as the audio thread last had it
    int asked;                   // the number before, and 1, while a change of it waits for the book

    _Atomic float values[SLOTS];
    atomic_bool dirty[SLOTS], any_dirty; // changed on the panel or by a loaded project
    short named[DEEP]; // the deep values a host may automate, which are those with a name
    int names;
    atomic_bool active;
    atomic_int skin, theme; // how the panel looks; the sound never sees it
    bool inner;      // `inner.c` drives this one, so no host tells the panel what it automates

    // The settings, on their way to the sound and, when a knob was taught, back to the panel.
    atomic_int rules[SETTINGS];
    atomic_bool ruled[SETTINGS], any_ruled;
    atomic_bool taught[SETTINGS], any_taught;
    atomic_int learn; // the parameter that waits for a knob, -1 for none, -2 for nothing new
    atomic_uint heard;
    atomic_bool turned[SLOTS], any_turned; // moved by a knob, for the panel to show

    // The outputs of single drums, a bit for each, and the side input, while the host uses them.
    atomic_uint apart;
    atomic_bool listening;
    float parts[DRUMS * 2 * CHUNK], side[CHUNK], spare[2][CHUNK];

    // Notes played on the panel, on their way to the sound. BEND in place of a note moves the pitch wheel.
    struct { int note; float velocity; } notes[NOTES];
    atomic_uint note_in, note_out;

    atomic_flag looking; // guards `telemetry`; the audio thread never waits for it
    float telemetry[TELEMETRY];

    Steinberg_Vst_IComponentHandler *handler;
    Editor *editor;
    int width, height; // how big the window was last time
} Drip;

// Your own sounds as they are on the disk, for every drip in this program. A panel has them too, but
// a keyboard may choose one while no window is open. The audio thread never waits long for `busy`.
static struct { atomic_flag busy; unsigned char *bytes; size_t length; unsigned long long changed; } BOOK = {.busy = ATOMIC_FLAG_INIT};

// The slot of what a host calls `id`, or -1.
static int slot_of(uint32_t id) { return id < PARAMS ? (int)id : id >= DEEP_FIRST && id < DEEP_FIRST + DEEP ? PARAMS + (int)(id - DEEP_FIRST) : -1; }
static uint32_t id_of(int slot) { return (uint32_t)(slot < PARAMS ? slot : DEEP_FIRST + slot - PARAMS); }
static int choices_of(int slot) { return slot < PARAMS ? drip_param_choices(slot) : drip_deep_choices(slot - PARAMS); }

// The name of a slot, which is empty for a deep value that isn't worth automating.
static char *name_of(int slot, char out[64]) {
    out[slot < PARAMS ? drip_host_name(slot, (uint8_t *)out, 63) : drip_deep_name(slot - PARAMS, (uint8_t *)out, 63)] = 0;
    return out;
}

// The slot of a parameter that a host may ask about, or -1.
static int known(Steinberg_Vst_ParamID id) {
    char name[64];
    int slot = slot_of(id);
    return slot >= 0 && *name_of(slot, name) ? slot : -1;
}

// A new value on its way to the sound.
static void change(Drip *d, int slot, float value) {
    atomic_store(&d->values[slot], value);
    atomic_store(&d->dirty[slot], true);
    atomic_store(&d->any_dirty, true);
}

static int number(float value) { return (int)(value * (drip_param_choices(P_PRESET) - 1) + 0.5f); }

// The sound gets a value.
static void sound(Drip *d, int slot, float value) {
    if (slot == P_PRESET) d->playing = number(value);
    if (slot >= PARAMS) return drip_deep(d->engine, slot - PARAMS, value);
    drip_param(d->engine, slot, value);
    drip_midi_param(d->ears, slot, value);
}

static void look(Drip *d) {
    if (atomic_flag_test_and_set_explicit(&d->looking, memory_order_acquire)) return;
    drip_telemetry(d->engine, d->telemetry, TELEMETRY);
    atomic_flag_clear_explicit(&d->looking, memory_order_release);
}

// MIDI moved a knob: the panel and the host should know.
static void heard(Drip *d, struct Steinberg_Vst_ProcessData *data, i32 at, int slot, float value) {
    atomic_store_explicit(&d->values[slot], value, memory_order_relaxed);
    atomic_store(&d->turned[slot], true);
    atomic_store(&d->any_turned, true);
    struct Steinberg_Vst_IParameterChanges *c = data && known(id_of(slot)) >= 0 ? data->outputParameterChanges : NULL;
    Steinberg_Vst_ParamID tag = id_of(slot);
    i32 index = 0;
    struct Steinberg_Vst_IParamValueQueue *q = c ? c->lpVtbl->addParameterData(c, &tag, &index) : NULL;
    if (q) q->lpVtbl->addPoint(q, at, value, &index);
}

// Only the number of the sound changed, from `was`. What else belongs to it comes from the book.
static void answer(Drip *d, struct Steinberg_Vst_ProcessData *data, i32 at, int was) {
    if (was == d->playing) return;
    int tries = 0;
    while (atomic_flag_test_and_set_explicit(&BOOK.busy, memory_order_acquire)) {
        if (++tries < 1000) continue;
        if (!d->asked) d->asked = was + 1; // the next block tries again
        return;
    }
    if (d->asked) was = d->asked - 1;
    d->asked = 0;
    float row[SLOTS];
    for (int i = 0; i < SLOTS; i++) row[i] = atomic_load_explicit(&d->values[i], memory_order_relaxed);
    bool more = drip_book_answer(BOOK.bytes ? BOOK.bytes : (const unsigned char *)"", BOOK.length, was, row, SLOTS);
    atomic_flag_clear_explicit(&BOOK.busy, memory_order_release);
    for (int i = 0; more && i < SLOTS; i++) {
        if (row[i] == atomic_load_explicit(&d->values[i], memory_order_relaxed)) continue;
        sound(d, i, clean(row[i]));
        heard(d, data, at, i, clean(row[i]));
    }
}

// Does what MIDI came to mean.
static void hear(Drip *d, struct Steinberg_Vst_ProcessData *data, i32 at) {
    float out[2];
    for (int kind; (kind = drip_midi_poll(d->ears, out, 2)) != 0;) {
        int id = (int)out[0];
        if (kind == 11) {
            atomic_store(&d->rules[id], (int)out[1]);
            atomic_store(&d->taught[id], true);
            atomic_store(&d->any_taught, true);
            continue;
        }
        drip_midi_apply(d->engine, kind, id, out[1]);
        int slot = kind == 1 || kind == 10 ? id : kind == 14 ? PARAMS + id : -1, was = d->playing;
        // A sound brings hundreds of deep values, most of them where they were.
        if (slot < 0 || (kind == 14 && atomic_load_explicit(&d->values[slot], memory_order_relaxed) == out[1])) continue;
        heard(d, data, at, slot, out[1]);
        if (slot != P_PRESET) continue;
        d->playing = number(out[1]);
        answer(d, data, at, was);
    }
}

static void wake(Drip *d) {
    memset(d->engine, 0, sizeof *d->engine);
    drip_engine_init(d->engine, (float)d->rate);
    memset(d->ears, 0, sizeof *d->ears);
    drip_midi_init(d->ears);
    memset(d->moved, 0, sizeof d->moved);
    for (int i = 0; i < SETTINGS; i++) {
        atomic_store(&d->ruled[i], false);
        drip_midi_set(d->ears, i, atomic_load(&d->rules[i]));
    }
    for (int i = 0; i < SLOTS; i++) {
        atomic_store(&d->dirty[i], false);
        sound(d, i, atomic_load(&d->values[i]));
    }
    hear(d, NULL, 0);
    atomic_store(&d->note_out, atomic_load(&d->note_in));
    d->since = 0;
    d->asked = 0;
    look(d);
}

// What the panel changed since the last block.
static void catch_up(Drip *d) {
    if (atomic_exchange(&d->any_dirty, false)) {
        for (int i = 0; i < SLOTS; i++) {
            if (atomic_exchange(&d->dirty[i], false)) sound(d, i, atomic_load(&d->values[i]));
        }
    }
    if (atomic_exchange(&d->any_ruled, false)) {
        for (int i = 0; i < SETTINGS; i++) {
            if (atomic_exchange(&d->ruled[i], false)) drip_midi_set(d->ears, i, atomic_load(&d->rules[i]));
        }
    }
    int learn = atomic_exchange(&d->learn, -2);
    if (learn != -2) drip_midi_learn(d->ears, learn);
    unsigned out = atomic_load_explicit(&d->note_out, memory_order_relaxed);
    unsigned in = atomic_load_explicit(&d->note_in, memory_order_acquire);
    for (; out != in; out++) {
        int note = d->notes[out % NOTES].note;
        float value = d->notes[out % NOTES].velocity;
        if (note == BEND) drip_bend(d->engine, value);
        else drip_note(d->engine, note, value);
    }
    atomic_store_explicit(&d->note_out, out, memory_order_release);
}

// A parameter or a controller reaches the sound.
static void turn(Drip *d, struct Steinberg_Vst_ProcessData *data, i32 at, uint32_t id, double value) {
    int slot = slot_of(id), was = d->playing;
    if (slot >= 0) {
        atomic_store_explicit(&d->values[slot], clean(value), memory_order_relaxed);
        sound(d, slot, clean(value));
        if (d->inner) {
            atomic_store(&d->turned[slot], true);
            atomic_store(&d->any_turned, true);
        }
        if (slot == P_PRESET) answer(d, data, at, was);
        return;
    }
    if (id == DRIP_PICK) return drip_midi_load(d->ears, number(clean(value)));
    if (id >= CC_FIRST && id < CC_END) {
        uint32_t which = id - CC_FIRST, bit = 1u << (which % 32), *moved = &d->moved[which / 32];
        int cc = (int)(which % CCS);
        // Some hosts begin by sending every parameter where it already rests. That is no hand on a knob.
        if (!(*moved & bit) && cc != CC_PROGRAM && (cc < 120 || cc > 127) && value == (cc == CC_BEND ? 0.5 : 0.0)) return;
        *moved |= bit;
        drip_midi_control(d->ears, (int)which / CCS, cc, clean(value));
        return;
    }
    // These have no channel, so they come from one that is heard.
    int only = drip_midi_get(d->ears, S_CHANNEL), channel = only > 0 ? only - 1 : 0;
    if (id == MIDI_BEND) drip_midi_control(d->ears, channel, CC_BEND, clean(value));
    if (id == MIDI_PROGRAM) drip_midi_control(d->ears, channel, CC_PROGRAM, clean(value));
    for (int c = 0; id == MIDI_PEDAL && c < 16; c++) drip_midi_control(d->ears, c, 64, clean(value));
    if (id == MIDI_OFF && value > 0) drip_midi_control(d->ears, channel, 120, 0);
}

static Result drip_query(Drip *d, const Steinberg_TUID iid, void **out) {
    if (!out) return Steinberg_kInvalidArgument;
    *out = NULL;
    if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPluginBase_iid) || same(iid, Steinberg_Vst_IComponent_iid)) *out = &d->component;
    else if (same(iid, Steinberg_Vst_IAudioProcessor_iid)) *out = &d->processor;
    else if (same(iid, Steinberg_Vst_IEditController_iid)) *out = &d->controller;
    else if (same(iid, Steinberg_Vst_IMidiMapping_iid)) *out = &d->midi;
    else if (same(iid, Steinberg_Vst_IProcessContextRequirements_iid)) *out = &d->needs;
    else if (same(iid, Steinberg_Vst_IUnitInfo_iid)) *out = &d->units;
    if (!*out) return Steinberg_kNoInterface;
    atomic_fetch_add(&d->refs, 1);
    return OK;
}

static void let_go_of_handler(Drip *d) {
    if (d->handler) d->handler->lpVtbl->release(d->handler);
    d->handler = NULL;
}

static uint32_t drip_release(Drip *d) {
    uint32_t left = atomic_fetch_sub(&d->refs, 1) - 1;
    if (left == 0) {
        let_go_of_handler(d);
        free(d->engine);
        free(d->ears);
        free(d);
    }
    return left;
}

#define UNKNOWN(name, field) \
    static Result CALL name##_query(void *p, const Steinberg_TUID iid, void **out) { return drip_query(OF(Drip, field, p), iid, out); } \
    static Steinberg_uint32 CALL name##_add(void *p) { return atomic_fetch_add(&OF(Drip, field, p)->refs, 1) + 1; } \
    static Steinberg_uint32 CALL name##_release(void *p) { return drip_release(OF(Drip, field, p)); }

UNKNOWN(component, component)
UNKNOWN(processor, processor)
UNKNOWN(controller, controller)
UNKNOWN(midi, midi)
UNKNOWN(needs, needs)
UNKNOWN(units, units)

// ---- component

static Result CALL component_initialize(void *p, struct Steinberg_FUnknown *host) { (void)p, (void)host; return OK; }
static Result CALL component_terminate(void *p) { let_go_of_handler(OF(Drip, component, p)); return OK; }
static Result CALL component_controller_id(void *p, Steinberg_TUID id) { (void)p, (void)id; return Steinberg_kNotImplemented; }
static Result CALL component_io_mode(void *p, Steinberg_Vst_IoMode mode) { (void)p, (void)mode; return Steinberg_kNotImplemented; }

// Notes come in, and sound goes out. Beside the main output each kind of drum has one, and there is
// an input for what the sound makes room for. Hosts only see those as off until someone wants them.
static i32 bus_count(Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir) {
    bool in = dir == Steinberg_Vst_BusDirections_kInput;
    if (!in && dir != Steinberg_Vst_BusDirections_kOutput) return 0;
    if (type == Steinberg_Vst_MediaTypes_kAudio) return in ? 1 : 1 + DRUMS;
    return type == Steinberg_Vst_MediaTypes_kEvent && in;
}

static bool has_bus(Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir, i32 index) { return index >= 0 && index < bus_count(type, dir); }

static i32 CALL component_bus_count(void *p, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir) { (void)p; return bus_count(type, dir); }

static Result CALL component_bus_info(void *p, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir, i32 index, struct Steinberg_Vst_BusInfo *bus) {
    (void)p;
    if (!bus || !has_bus(type, dir, index)) return Steinberg_kInvalidArgument;
    bool audio = type == Steinberg_Vst_MediaTypes_kAudio, in = dir == Steinberg_Vst_BusDirections_kInput;
    bool extra = audio && (in || index > 0);
    char name[64] = "out";
    if (extra && !in) name[drip_drum_name(index - 1, (uint8_t *)name, sizeof name - 1)] = 0;
    bus->mediaType = type;
    bus->direction = dir;
    bus->channelCount = audio ? 2 : 16;
    wide(bus->name, !audio ? "notes" : in ? "sidechain" : name, 128);
    bus->busType = extra ? Steinberg_Vst_BusTypes_kAux : Steinberg_Vst_BusTypes_kMain;
    bus->flags = extra ? 0 : Steinberg_Vst_BusInfo_BusFlags_kDefaultActive;
    return OK;
}

static Result CALL component_routing(void *p, struct Steinberg_Vst_RoutingInfo *in, struct Steinberg_Vst_RoutingInfo *out) { (void)p, (void)in, (void)out; return Steinberg_kNotImplemented; }

static Result CALL component_activate_bus(void *p, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir, i32 index, Steinberg_TBool on) {
    Drip *d = OF(Drip, component, p);
    if (!has_bus(type, dir, index)) return Steinberg_kInvalidArgument;
    if (type != Steinberg_Vst_MediaTypes_kAudio) return OK;
    if (dir == Steinberg_Vst_BusDirections_kInput) atomic_store(&d->listening, on != 0);
    else if (index > 0 && on) atomic_fetch_or(&d->apart, 1u << (index - 1));
    else if (index > 0) atomic_fetch_and(&d->apart, ~(1u << (index - 1)));
    return OK;
}

static bool book_path(char out[PATH_ROOM]) { return file_own(out, NULL, "sounds.drip"); }

// The book for all drips is what is in the file now. Frees `bytes` when they are old.
static void book_share(unsigned char *bytes, size_t length, unsigned long long changed) {
    while (atomic_flag_test_and_set_explicit(&BOOK.busy, memory_order_acquire)) {}
    unsigned char *old = BOOK.bytes;
    BOOK.bytes = bytes, BOOK.length = length, BOOK.changed = changed;
    atomic_flag_clear_explicit(&BOOK.busy, memory_order_release);
    free(old);
}

static void book_open(void) {
    char path[PATH_ROOM];
    if (!book_path(path)) return;
    unsigned long long changed = file_changed(path);
    while (atomic_flag_test_and_set_explicit(&BOOK.busy, memory_order_acquire)) {}
    bool same = BOOK.changed == changed;
    atomic_flag_clear_explicit(&BOOK.busy, memory_order_release);
    if (same) return;
    size_t n;
    unsigned char *bytes = file_read(path, &n);
    book_share(bytes, bytes ? n : 0, changed);
}

static Result CALL component_active(void *p, Steinberg_TBool on) {
    Drip *d = OF(Drip, component, p);
    atomic_store(&d->active, false);
    if (on) book_open();
    wake(d);
    atomic_store(&d->active, on != 0);
    return OK;
}

// A saved sound is "drip", the number of values, then each value as a little-endian float.
static bool move_all(struct Steinberg_IBStream *s, unsigned char *bytes, i32 n, bool write) {
    while (n > 0) {
        i32 done = 0;
        Result r = write ? s->lpVtbl->write(s, bytes, n, &done) : s->lpVtbl->read(s, bytes, n, &done);
        if (r != OK || done <= 0 || done > n) return false;
        bytes += done;
        n -= done;
    }
    return true;
}

static void put32(unsigned char *out, uint32_t v) { for (int i = 0; i < 4; i++) out[i] = (unsigned char)(v >> (8 * i)); }
static uint32_t get32(const unsigned char *in) { return in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24; }

static void editor_value(Editor *e, int slot, float value);
static void editor_skin(Editor *e, int skin);
static void editor_theme(Editor *e, int theme);
static void editor_rule(Editor *e, int id, int value);

static void rule(Drip *d, int id, int value) {
    atomic_store(&d->rules[id], value);
    atomic_store(&d->ruled[id], true);
    atomic_store(&d->any_ruled, true);
}

static void put_floats(unsigned char *out, const _Atomic float *in, int n) {
    for (int i = 0; i < n; i++) {
        float v = atomic_load(&in[i]);
        uint32_t bits;
        memcpy(&bits, &v, 4);
        put32(out + i * 4, bits);
    }
}

static float get_float(const unsigned char *in) {
    uint32_t bits = get32(in);
    float v;
    memcpy(&v, &bits, 4);
    return clean(v);
}

// A project keeps "drip", how many parameters follow, those, the skin, how many settings follow,
// and those. After that come parts that each have a name of four letters and a length, so that a
// drip can skip what it doesn't know. "deep" has how many deep values follow, and those.
// "look" keeps just the theme number, so another desktop can supply its own colours.
static Result CALL component_get_state(void *p, struct Steinberg_IBStream *s) {
    Drip *d = OF(Drip, component, p);
    if (!s) return Steinberg_kInvalidArgument;
    unsigned char bytes[8 + PARAMS * 4 + 8 + SETTINGS * 4 + 12 + DEEP * 4 + 12] = "drip";
    put32(bytes + 4, PARAMS);
    put_floats(bytes + 8, d->values, PARAMS);
    unsigned char *rest = bytes + 8 + PARAMS * 4;
    put32(rest, (uint32_t)atomic_load(&d->skin));
    put32(rest + 4, SETTINGS);
    for (int i = 0; i < SETTINGS; i++) put32(rest + 8 + i * 4, (uint32_t)atomic_load(&d->rules[i]));
    rest += 8 + SETTINGS * 4;
    memcpy(rest, "deep", 4);
    put32(rest + 4, 4 + DEEP * 4);
    put32(rest + 8, DEEP);
    put_floats(rest + 12, d->values + PARAMS, DEEP);
    rest += 12 + DEEP * 4;
    memcpy(rest, "look", 4);
    put32(rest + 4, 4);
    int theme = atomic_load(&d->theme);
    put32(rest + 8, theme < 0 ? 0 : (uint32_t)theme);
    return move_all(s, bytes, sizeof bytes, true) ? OK : NO;
}

static bool skip(struct Steinberg_IBStream *s, uint32_t n) {
    unsigned char bytes[1024];
    for (uint32_t m; n > 0; n -= m) {
        m = n < sizeof bytes ? n : sizeof bytes;
        if (!move_all(s, bytes, (i32)m, false)) return false;
    }
    return true;
}

static void load(Drip *d, int slot, float value) {
    change(d, slot, value);
    editor_value(d->editor, slot, value);
}

static Result CALL component_set_state(void *p, struct Steinberg_IBStream *s) {
    Drip *d = OF(Drip, component, p);
    if (!s) return Steinberg_kInvalidArgument;
    unsigned char bytes[8 + PARAMS * 4];
    if (!move_all(s, bytes, 8, false) || memcmp(bytes, "drip", 4) != 0) return NO;
    uint32_t all = get32(bytes + 4), n = all > PARAMS ? PARAMS : all; // a later drip may save more
    if (!move_all(s, bytes + 8, (i32)n * 4, false)) return NO;
    for (uint32_t i = 0; i < n; i++) load(d, (int)i, get_float(bytes + 8 + i * 4));
    if (all == OLD_PARAMS) {
        // Before the library there were 16 sounds and fewer parameters. The new ones rest.
        float rest[PARAMS];
        drip_preset(0, rest, PARAMS);
        rest[P_PRESET] = floorf(atomic_load(&d->values[P_PRESET]) * 15 + 0.5f) / 1023;
        for (int i = P_PRESET; i < PARAMS; i = i < OLD_PARAMS ? OLD_PARAMS : i + 1) load(d, i, rest[i]);
    }
    // The first drip had no skins, so its projects end here.
    unsigned char head[8], more[SETTINGS * 4];
    bool goes_on = all == n && move_all(s, head, 4, false) && get32(head) < 64;
    if (goes_on) {
        atomic_store(&d->skin, (int)get32(head));
        editor_skin(d->editor, (int)get32(head));
    }
    // The settings came after that. Without them, they rest.
    goes_on = goes_on && move_all(s, head, 4, false);
    uint32_t saved = goes_on ? get32(head) : 0, kept = saved > SETTINGS ? SETTINGS : saved;
    if (kept && !move_all(s, more, (i32)kept * 4, false)) kept = 0, goes_on = false;
    for (int i = 0; i < SETTINGS; i++) {
        int v = (uint32_t)i < kept ? (int)get32(more + i * 4) : drip_setting_rest(i);
        rule(d, i, v);
        editor_rule(d->editor, i, v);
    }
    // Then the parts with a name.
    int theme = 0; // projects from before themes keep their original colours
    float deep[DEEP];
    for (int i = 0; i < DEEP; i++) deep[i] = drip_deep_rest(i);
    goes_on = goes_on && saved < 1 << 20 && skip(s, (saved - kept) * 4);
    while (goes_on && move_all(s, head, 8, false)) {
        uint32_t length = get32(head + 4);
        if (memcmp(head, "deep", 4) == 0 && length >= 4) {
            unsigned char value[4];
            if (!move_all(s, value, 4, false)) break;
            length -= 4;
            uint32_t count = get32(value);
            for (uint32_t i = 0; i < count && i < DEEP && length >= 4 && move_all(s, value, 4, false); i++, length -= 4) deep[i] = get_float(value);
        } else if (memcmp(head, "look", 4) == 0 && length == 4) {
            unsigned char value[4];
            if (!move_all(s, value, 4, false)) break;
            length = 0;
            if (get32(value) < (uint32_t)drip_theme_count()) theme = (int)get32(value);
        }
        goes_on = skip(s, length);
    }
    atomic_store(&d->theme, theme);
    editor_theme(d->editor, theme);
    for (int i = 0; i < DEEP; i++) load(d, PARAMS + i, deep[i]);
    return OK;
}

static Steinberg_Vst_IComponentVtbl COMPONENT = {
    component_query, component_add, component_release, component_initialize, component_terminate,
    component_controller_id, component_io_mode, component_bus_count, component_bus_info, component_routing,
    component_activate_bus, component_active, component_set_state, component_get_state,
};

// ---- processor

// A host may offer any number of the outputs, as long as all it offers are stereo.
static Result CALL processor_set_buses(void *p, Steinberg_Vst_SpeakerArrangement *in, i32 ins, Steinberg_Vst_SpeakerArrangement *out, i32 outs) {
    (void)p;
    if (ins < 0 || ins > 1 || outs < 1 || outs > 1 + DRUMS || !out || (ins && !in)) return NO;
    if (ins && in[0] != Steinberg_Vst_SpeakerArr_kStereo) return NO;
    for (i32 i = 0; i < outs; i++) if (out[i] != Steinberg_Vst_SpeakerArr_kStereo) return NO;
    return OK;
}

static Result CALL processor_get_bus(void *p, Steinberg_Vst_BusDirection dir, i32 index, Steinberg_Vst_SpeakerArrangement *arr) {
    (void)p;
    if (!arr || !has_bus(Steinberg_Vst_MediaTypes_kAudio, dir, index)) return Steinberg_kInvalidArgument;
    *arr = Steinberg_Vst_SpeakerArr_kStereo;
    return OK;
}

static Result CALL processor_sample_size(void *p, i32 size) { (void)p; return size == Steinberg_Vst_SymbolicSampleSizes_kSample32 ? OK : NO; }
static Steinberg_uint32 CALL processor_latency(void *p) { (void)p; return 0; }

static Result CALL processor_setup(void *p, struct Steinberg_Vst_ProcessSetup *setup) {
    Drip *d = OF(Drip, processor, p);
    if (!setup || atomic_load(&d->active) || !(setup->sampleRate >= 8000 && setup->sampleRate <= 384000)) return NO;
    if (setup->symbolicSampleSize != Steinberg_Vst_SymbolicSampleSizes_kSample32) return NO;
    d->rate = setup->sampleRate;
    return OK;
}

static Result CALL processor_processing(void *p, Steinberg_TBool on) { (void)p, (void)on; return OK; }

static void time_passes(Drip *d, const struct Steinberg_Vst_ProcessContext *t) {
    if (!t) return;
    bool tempo = t->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kTempoValid;
    bool place = t->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kProjectTimeMusicValid;
    bool playing = t->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kPlaying;
    float bpm = tempo && t->tempo > 1 ? (float)t->tempo : 0;
    drip_transport(d->engine, bpm, playing && place, place ? t->projectTimeMusic : 0);
}

// The two channels of a bus, each NULL if it isn't there. Hosts leave out buses they don't use.
typedef struct { float *ch[2]; } Pair;

static Pair pair(struct Steinberg_Vst_AudioBusBuffers *buses, i32 count, i32 index) {
    Pair p = {{NULL, NULL}};
    struct Steinberg_Vst_AudioBusBuffers *b = buses && index < count ? &buses[index] : NULL;
    if (!b || !b->Steinberg_Vst_AudioBusBuffers_channelBuffers32) return p;
    for (int c = 0; c < 2 && c < b->numChannels; c++) p.ch[c] = b->Steinberg_Vst_AudioBusBuffers_channelBuffers32[c];
    return p;
}

// Where this block's sound goes, and what it listens to.
typedef struct { Pair main, side, drum[DRUMS]; unsigned apart; } Places;

static Places find_places(Drip *d, struct Steinberg_Vst_ProcessData *data) {
    Places to = {.main = pair(data->outputs, data->numOutputs, 0)};
    if (!to.main.ch[1]) to.main.ch[0] = NULL;
    if (atomic_load_explicit(&d->listening, memory_order_relaxed)) to.side = pair(data->inputs, data->numInputs, 0);
    unsigned apart = atomic_load_explicit(&d->apart, memory_order_relaxed);
    for (int i = 0; i < DRUMS; i++) {
        to.drum[i] = pair(data->outputs, data->numOutputs, i + 1);
        if (!to.drum[i].ch[0]) continue;
        if (apart >> i & 1) to.apart |= 1u << i;
        else for (int c = 0; c < 2 && data->numSamples > 0; c++) if (to.drum[i].ch[c]) memset(to.drum[i].ch[c], 0, (size_t)data->numSamples * 4);
    }
    for (i32 i = 0; data->outputs && i < data->numOutputs; i++) data->outputs[i].silenceFlags = i == 0 || (i <= DRUMS && to.apart >> (i - 1) & 1) ? 0 : 3;
    return to;
}

static void render(Drip *d, const Places *to, i32 at, i32 end) {
    if (!to->main.ch[0] && !to->apart) return;
    for (i32 n; at < end; at += n) {
        n = end - at < CHUNK ? end - at : CHUNK;
        // An input may share its memory with an output, so it is read first.
        const float *a = to->side.ch[0], *b = to->side.ch[1] ? to->side.ch[1] : a;
        for (i32 i = 0; a && i < n; i++) d->side[i] = 0.5f * (a[at + i] + b[at + i]);
        float *left = to->main.ch[0] ? to->main.ch[0] + at : d->spare[0], *right = to->main.ch[0] ? to->main.ch[1] + at : d->spare[1];
        size_t size = (size_t)n;
        drip_render_all(d->engine, left, size, right, size, d->side, a ? size : 0, d->parts, to->apart ? size * 2 * DRUMS : 0, to->apart);
        for (int i = 0; i < DRUMS * 2; i++) {
            float *out = to->apart >> (i / 2) & 1 ? to->drum[i / 2].ch[i % 2] : NULL;
            if (out) memcpy(out + at, d->parts + (size_t)i * size, size * 4);
        }
    }
}

static Result process(Drip *d, struct Steinberg_Vst_ProcessData *data) {
    Places to = find_places(d, data);
    time_passes(d, data->processContext);

    catch_up(d);
    hear(d, data, 0);
    if (d->asked) answer(d, data, 0, d->asked - 1);

    struct Steinberg_Vst_IParamValueQueue *queues[QUEUES];
    i32 points[QUEUES];
    int queue_count = 0;
    if (data->inputParameterChanges) {
        struct Steinberg_Vst_IParameterChanges *c = data->inputParameterChanges;
        i32 n = c->lpVtbl->getParameterCount(c);
        for (i32 i = 0; i < n && i < ALL_PARAMS + DEEP; i++) {
            struct Steinberg_Vst_IParamValueQueue *q = c->lpVtbl->getParameterData(c, i);
            if (!q) continue;
            if (queue_count < QUEUES) {
                points[queue_count] = 0;
                queues[queue_count++] = q;
                // Another sound first, then what moves on top of it.
                if (q->lpVtbl->getParameterId(q) == P_PRESET) queues[queue_count - 1] = queues[0], queues[0] = q;
                continue;
            }
            // More than anyone can turn at once: go straight to where these end up.
            i32 when;
            double value;
            if (q->lpVtbl->getPoint(q, q->lpVtbl->getPointCount(q) - 1, &when, &value) != OK) continue;
            turn(d, data, 0, q->lpVtbl->getParameterId(q), value);
            hear(d, data, 0);
        }
    }
    struct Steinberg_Vst_IEventList *events = data->inputEvents;
    i32 event_count = events ? events->lpVtbl->getEventCount(events) : 0, event_at = 0;

    // Render up to the next thing that happens, let it happen, and go on.
    i32 total = data->numSamples > 0 ? data->numSamples : 0, at = 0;
    for (;;) {
        i32 next = total;
        for (int i = 0; i < queue_count; i++) {
            struct Steinberg_Vst_IParamValueQueue *q = queues[i];
            i32 when;
            double value;
            for (; points[i] < q->lpVtbl->getPointCount(q); points[i]++) {
                if (q->lpVtbl->getPoint(q, points[i], &when, &value) != OK) continue;
                if (when > at && at < total) {
                    if (when < next) next = when;
                    break;
                }
                turn(d, data, at, q->lpVtbl->getParameterId(q), value);
                hear(d, data, at);
            }
        }
        for (; event_at < event_count; event_at++) {
            struct Steinberg_Vst_Event e;
            if (events->lpVtbl->getEvent(events, event_at, &e) != OK) continue;
            if (e.sampleOffset > at && at < total) {
                if (e.sampleOffset < next) next = e.sampleOffset;
                break;
            }
            if (e.type == Steinberg_Vst_Event_EventTypes_kNoteOnEvent) drip_midi_note(d->ears, e.Steinberg_Vst_Event_noteOn.channel, e.Steinberg_Vst_Event_noteOn.pitch, e.Steinberg_Vst_Event_noteOn.velocity);
            if (e.type == Steinberg_Vst_Event_EventTypes_kNoteOffEvent) drip_midi_note(d->ears, e.Steinberg_Vst_Event_noteOff.channel, e.Steinberg_Vst_Event_noteOff.pitch, 0);
            if (e.type == Steinberg_Vst_Event_EventTypes_kPolyPressureEvent) drip_midi_pressure(d->ears, e.Steinberg_Vst_Event_polyPressure.channel, e.Steinberg_Vst_Event_polyPressure.pitch, e.Steinberg_Vst_Event_polyPressure.pressure);
            hear(d, data, at);
        }
        if (at >= total) break;
        render(d, &to, at, next);
        at = next;
    }

    atomic_store_explicit(&d->heard, drip_midi_last(d->ears), memory_order_relaxed);
    d->since += (uint32_t)total;
    if (d->since > d->rate / 90) {
        d->since = 0;
        look(d);
    }
    return OK;
}

static Result CALL processor_process(void *p, struct Steinberg_Vst_ProcessData *data) {
    Drip *d = OF(Drip, processor, p);
    if (!data || !atomic_load(&d->active)) return NO;
    // Tiny numbers at the end of an echo are slow to work with, so round them to nothing.
#if defined(__SSE__) || defined(_M_X64)
    unsigned before = _mm_getcsr();
    _mm_setcsr(before | 0x8040);
#elif defined(__aarch64__)
    uint64_t before;
    __asm__ volatile("mrs %0, fpcr" : "=r"(before));
    __asm__ volatile("msr fpcr, %0" : : "r"(before | (1ull << 24)));
#endif
    Result r = process(d, data);
#if defined(__SSE__) || defined(_M_X64)
    _mm_setcsr(before);
#elif defined(__aarch64__)
    __asm__ volatile("msr fpcr, %0" : : "r"(before));
#endif
    return r;
}

static Steinberg_uint32 CALL processor_tail(void *p) { return (Steinberg_uint32)(OF(Drip, processor, p)->rate * 12); }

static Steinberg_Vst_IAudioProcessorVtbl PROCESSOR = {
    processor_query, processor_add, processor_release, processor_set_buses, processor_get_bus, processor_sample_size,
    processor_latency, processor_setup, processor_processing, processor_process, processor_tail,
};

static Steinberg_uint32 CALL needs_get(void *p) {
    (void)p;
    return Steinberg_Vst_IProcessContextRequirements_Flags_kNeedTempo
        | Steinberg_Vst_IProcessContextRequirements_Flags_kNeedProjectTimeMusic
        | Steinberg_Vst_IProcessContextRequirements_Flags_kNeedTransportState;
}

static Steinberg_Vst_IProcessContextRequirementsVtbl NEEDS = {needs_query, needs_add, needs_release, needs_get};

static Result CALL midi_get(void *p, i32 bus, Steinberg_int16 channel, Steinberg_Vst_CtrlNumber cc, Steinberg_Vst_ParamID *id) {
    (void)p;
    if (bus != 0 || !id || channel < 0 || channel > 15 || cc < 0 || cc >= CCS) return NO;
    *id = (uint32_t)(CC_FIRST + channel * CCS + cc);
    return OK;
}

static Steinberg_Vst_IMidiMappingVtbl MIDI = {midi_query, midi_add, midi_release, midi_get};

// ---- units: folders for the parameters, and the list of programs that hosts want to see before
// they pass on a program change

static i32 CALL units_count(void *p) {
    (void)p;
    uint8_t name[64];
    i32 n = 0;
    while (drip_host_group_name(n, name, sizeof name)) n++;
    return n;
}

static Result CALL units_info(void *p, i32 index, struct Steinberg_Vst_UnitInfo *info) {
    (void)p;
    char name[64];
    uint32_t n = drip_host_group_name(index, (uint8_t *)name, sizeof name - 1);
    if (n == 0 || !info) return Steinberg_kInvalidArgument;
    name[n] = 0;
    memset(info, 0, sizeof *info);
    info->id = index; // the first is what VST calls the root, and holds the others
    info->parentUnitId = index == 0 ? Steinberg_Vst_kNoParentUnitId : Steinberg_Vst_kRootUnitId;
    wide(info->name, name, 128);
    info->programListId = index == 0 ? MIDI_PROGRAM : Steinberg_Vst_kNoProgramListId;
    return OK;
}

static i32 CALL units_lists(void *p) { (void)p; return 1; }

static Result CALL units_list(void *p, i32 index, struct Steinberg_Vst_ProgramListInfo *info) {
    (void)p;
    if (index != 0 || !info) return Steinberg_kInvalidArgument;
    memset(info, 0, sizeof *info);
    info->id = MIDI_PROGRAM;
    wide(info->name, "sounds", 128);
    info->programCount = 128;
    return OK;
}

// The names of the first bank and on. After a bank select the numbers mean other sounds.
static Result CALL units_program(void *p, Steinberg_Vst_ProgramListID list, i32 index, Steinberg_Vst_String128 name) {
    (void)p;
    if (list != MIDI_PROGRAM || index < 0 || index > 127 || !name) return Steinberg_kInvalidArgument;
    char text[64];
    text[drip_param_text(P_PRESET, (float)index / 1023, (uint8_t *)text, sizeof text - 1)] = 0;
    wide(name, text, 128);
    return OK;
}

static Result CALL units_attribute(void *p, Steinberg_Vst_ProgramListID list, i32 index, Steinberg_Vst_CString key, Steinberg_Vst_String128 out) { (void)p, (void)list, (void)index, (void)key, (void)out; return NO; }
static Result CALL units_has_names(void *p, Steinberg_Vst_ProgramListID list, i32 index) { (void)p, (void)list, (void)index; return NO; }
static Result CALL units_pitch_name(void *p, Steinberg_Vst_ProgramListID list, i32 index, Steinberg_int16 pitch, Steinberg_Vst_String128 out) { (void)p, (void)list, (void)index, (void)pitch, (void)out; return NO; }
static Steinberg_Vst_UnitID CALL units_selected(void *p) { (void)p; return Steinberg_Vst_kRootUnitId; }
static Result CALL units_select(void *p, Steinberg_Vst_UnitID id) { return id >= 0 && id < units_count(p) ? OK : NO; }

static Result CALL units_by_bus(void *p, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir, i32 bus, i32 channel, Steinberg_Vst_UnitID *id) {
    (void)p, (void)channel;
    if (!id || !has_bus(type, dir, bus)) return NO;
    *id = Steinberg_Vst_kRootUnitId;
    return OK;
}

static Result CALL units_data(void *p, i32 id, i32 index, struct Steinberg_IBStream *s) { (void)p, (void)id, (void)index, (void)s; return Steinberg_kNotImplemented; }

static Steinberg_Vst_IUnitInfoVtbl UNITS = {
    units_query, units_add, units_release, units_count, units_info, units_lists, units_list, units_program,
    units_attribute, units_has_names, units_pitch_name, units_selected, units_select, units_by_bus, units_data,
};

// ---- controller

static Result CALL controller_initialize(void *p, struct Steinberg_FUnknown *host) { (void)p, (void)host; return OK; }
static Result CALL controller_terminate(void *p) { let_go_of_handler(OF(Drip, controller, p)); return OK; }
// The component has already saved and loaded everything there is.
static Result CALL controller_nothing(void *p, struct Steinberg_IBStream *s) { (void)p, (void)s; return OK; }
static i32 CALL controller_count(void *p) { return ALL_PARAMS + OF(Drip, controller, p)->names; }

static Result CALL controller_info(void *p, i32 index, struct Steinberg_Vst_ParameterInfo *info) {
    Drip *d = OF(Drip, controller, p);
    if (!info || index < 0 || index >= ALL_PARAMS + d->names) return Steinberg_kInvalidArgument;
    memset(info, 0, sizeof *info);
    if (index >= EARLY_PARAMS && index < ALL_PARAMS) {
        int which = index - EARLY_PARAMS, cc = which % CCS;
        char name[] = "midi 00 cc 000";
        name[5] = (char)('0' + (which / CCS + 1) / 10);
        name[6] = (char)('0' + (which / CCS + 1) % 10);
        name[11] = (char)('0' + cc / 100);
        name[12] = (char)('0' + cc / 10 % 10);
        name[13] = (char)('0' + cc % 10);
        info->id = (uint32_t)(CC_FIRST + which);
        wide(info->title, name, 128);
        info->defaultNormalizedValue = cc == CC_BEND ? 0.5 : 0;
        info->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden;
        return OK;
    }
    if (index >= PARAMS && index < EARLY_PARAMS) {
        static const char *const names[] = {"pitch bend", "pedal", "all notes off", "program"};
        info->id = (uint32_t)(MIDI_BEND + index - PARAMS);
        wide(info->title, names[index - PARAMS], 128);
        info->defaultNormalizedValue = info->id == MIDI_BEND ? 0.5 : 0;
        info->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden;
        if (info->id == MIDI_PROGRAM) {
            info->stepCount = 127;
            info->flags |= Steinberg_Vst_ParameterInfo_ParameterFlags_kIsProgramChange | Steinberg_Vst_ParameterInfo_ParameterFlags_kIsList;
        }
        return OK;
    }
    int slot = index < PARAMS ? index : PARAMS + d->named[index - ALL_PARAMS], choices = choices_of(slot);
    char name[64];
    float row[PARAMS];
    drip_preset(0, row, PARAMS);
    info->id = id_of(slot);
    wide(info->title, name_of(slot, name), 128);
    wide(info->shortTitle, name, 128);
    info->unitId = drip_host_group(slot);
    info->stepCount = choices > 0 ? choices - 1 : 0;
    info->defaultNormalizedValue = slot < PARAMS ? row[slot] : drip_deep_rest(slot - PARAMS);
    // "sound" only says which sound was picked. Its knobs are what a host should record.
    info->flags = slot == P_PRESET ? Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden : Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate;
    if (choices > 2) info->flags |= Steinberg_Vst_ParameterInfo_ParameterFlags_kIsList;
    return OK;
}

// Whether this only carries MIDI.
static bool is_midi(Steinberg_Vst_ParamID id) { return (id >= MIDI_BEND && id < MIDI_END) || (id >= CC_FIRST && id < CC_END); }

static int steps_of(Steinberg_Vst_ParamID id) {
    int slot = slot_of(id), choices = id == MIDI_PROGRAM ? 128 : slot >= 0 ? choices_of(slot) : 0;
    return choices > 1 ? choices - 1 : 0;
}

static Result CALL controller_text(void *p, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue value, Steinberg_Vst_String128 out) {
    (void)p;
    if (!out) return Steinberg_kInvalidArgument;
    char text[64];
    int slot = known(id);
    if (id == MIDI_PROGRAM) return units_program(p, MIDI_PROGRAM, (int)(clean(value) * 127 + 0.5f), out);
    if (is_midi(id)) {
        int n = (int)(clean(value) * 100 + 0.5f), i = 0;
        if (n >= 100) text[i++] = '1';
        if (n >= 10) text[i++] = (char)('0' + n / 10 % 10);
        text[i++] = (char)('0' + n % 10);
        text[i] = 0;
    } else if (slot >= PARAMS) {
        text[drip_deep_text(slot - PARAMS, clean(value), (uint8_t *)text, sizeof text - 1)] = 0;
    } else if (slot >= 0) {
        text[drip_param_text(slot, clean(value), (uint8_t *)text, sizeof text - 1)] = 0;
    } else {
        return Steinberg_kInvalidArgument;
    }
    wide(out, text, 128);
    return OK;
}

// The number at the start of a text, with thousands and thousandths worked in, and its unit.
static bool number_in(const Steinberg_char16 *text, double *out, char unit[8]) {
    int i = 0, n = 0;
    while (text[i] == ' ') i++;
    bool minus = text[i] == '-', any = false;
    if (minus || text[i] == '+') i++;
    double value = 0, place = 0;
    for (;; i++) {
        if (text[i] == '.' && place == 0) { place = 1; continue; }
        if (text[i] < '0' || text[i] > '9') break;
        any = true;
        value = value * 10 + (text[i] - '0');
        place *= 10;
    }
    if (place > 0) value /= place;
    for (; text[i] && n < 7; i++) if (text[i] != ' ') unit[n++] = (char)(text[i] >= 'A' && text[i] <= 'Z' ? text[i] + 32 : text[i]);
    unit[n] = 0;
    double scale = strcmp(unit, "khz") == 0 || strcmp(unit, "k") == 0 ? 1000 : strcmp(unit, "ms") == 0 ? 0.001 : 1;
    if (scale != 1) memmove(unit, unit + 1, (size_t)n); // "hz", nothing or "s" is left
    *out = (minus ? -value : value) * scale;
    return any;
}

// Finds the value whose text is what was typed, in the middle where many have it, or else the one
// that comes closest to that number.
static Result CALL controller_value(void *p, Steinberg_Vst_ParamID id, Steinberg_Vst_TChar *typed, Steinberg_Vst_ParamValue *out) {
    if (!typed || !out || (known(id) < 0 && !is_midi(id))) return NO;
    if (is_midi(id) && id != MIDI_PROGRAM) {
        int n = 0, i = 0;
        for (; typed[i] >= '0' && typed[i] <= '9' && n <= 100; i++) n = n * 10 + typed[i] - '0';
        if (i == 0 || typed[i] || n > 100) return NO;
        *out = n / 100.0;
        return OK;
    }
    int steps = steps_of(id) ? steps_of(id) : 1000;
    double wanted, from = 0, width = 1, best = -1, least = 0, first = -1, last = -1;
    char wanted_unit[8], unit[8];
    bool counts = number_in(typed, &wanted, wanted_unit);
    // The second time looks closer, around the best of the first.
    for (int round = 0; round < (steps_of(id) ? 1 : 2); round++) {
        for (int i = 0; i <= steps; i++) {
            Steinberg_Vst_String128 text;
            double v = from + width * i / steps, n;
            controller_text(p, id, v, text);
            int k = 0;
            while (text[k] && text[k] == typed[k]) k++;
            if (text[k] == typed[k]) {
                if (first < 0) first = v;
                last = v;
                continue;
            }
            if (first >= 0) break;
            if (!counts || !number_in(text, &n, unit) || (*wanted_unit && strcmp(unit, wanted_unit) != 0)) continue;
            if (best < 0 || fabs(n - wanted) < least) best = v, least = fabs(n - wanted);
        }
        if (first >= 0) {
            *out = steps_of(id) || first == 0 ? first : last == 1 ? last : (first + last) / 2;
            return OK;
        }
        if (best < 0) return NO;
        from = best > 0.001 ? best - 0.001 : 0;
        width = best < 0.999 ? best + 0.001 - from : 1 - from;
    }
    *out = best;
    return OK;
}

static Steinberg_Vst_ParamValue CALL controller_plain(void *p, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) {
    (void)p;
    int steps = steps_of(id);
    return steps ? floor(clean(v) * steps + 0.5) : v;
}

static Steinberg_Vst_ParamValue CALL controller_normal(void *p, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) {
    (void)p;
    int steps = steps_of(id);
    return steps ? v / steps : v;
}

static Steinberg_Vst_ParamValue CALL controller_get(void *p, Steinberg_Vst_ParamID id) {
    if (slot_of(id) >= 0) return atomic_load(&OF(Drip, controller, p)->values[slot_of(id)]);
    return id == MIDI_BEND || (id >= CC_FIRST && id < CC_END && (id - CC_FIRST) % CCS == CC_BEND) ? 0.5 : 0;
}

static Result CALL controller_set(void *p, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) {
    Drip *d = OF(Drip, controller, p);
    if (is_midi(id)) return OK;
    int slot = known(id);
    if (slot < 0) return Steinberg_kInvalidArgument;
    atomic_store(&d->values[slot], clean(v)); // the sound hears of it in `process`
    editor_value(d->editor, slot, clean(v));
    return OK;
}

static Result CALL controller_handler(void *p, struct Steinberg_Vst_IComponentHandler *h) {
    Drip *d = OF(Drip, controller, p);
    if (h) h->lpVtbl->addRef(h);
    let_go_of_handler(d);
    d->handler = h;
    return OK;
}

static struct Steinberg_IPlugView *CALL controller_view(void *p, Steinberg_FIDString name);

static Steinberg_Vst_IEditControllerVtbl CONTROLLER = {
    controller_query, controller_add, controller_release, controller_initialize, controller_terminate,
    controller_nothing, controller_nothing, controller_nothing, controller_count, controller_info, controller_text,
    controller_value, controller_plain, controller_normal, controller_get, controller_set, controller_handler, controller_view,
};

// ---- the window

struct Editor {
    Steinberg_IPlugViewVtbl *view;
    Steinberg_IPlugViewContentScaleSupportVtbl *scale;
    atomic_uint refs;
    Drip *drip;
    Steinberg_IPlugFrame *frame;
    Pane *window;
    drip_Panel panel;
    int width, height;  // what the host gave us
    double density;     // pixels for each of the host's units, 2 on a Mac with a sharp screen
    int w, h;           // the picture's size in pixels
    uint32_t *front, *back;
    int32_t rects[RECTS];
    float telemetry[TELEMETRY];
    double last, down_at, x, y;
    uint32_t held[(SLOTS + 31) / 32]; // values between a begin and an end
    bool pressed;
    int wish;                  // a file to open, 1, or to save, 1 and its kind, once the hand lets go
    double looked;             // when we last looked whether another drip changed the book
    unsigned long long book;   // how that file was then
    unsigned char *base;       // and what was in it
    size_t base_length;
    bool broken, unsaved;      // nobody can read that file; it still has to be written
#ifdef __linux__
    double theme_checked;
    unsigned long long palette;
#endif
};

static void editor_value(Editor *e, int slot, float value) {
    if (!e) return;
    if (slot < PARAMS) drip_panel_param(&e->panel, slot, value);
    else drip_panel_deep(&e->panel, slot - PARAMS, value);
}

static void editor_skin(Editor *e, int skin) {
    if (e) drip_panel_skin(&e->panel, skin);
}

static void editor_theme(Editor *e, int theme) {
    if (e) drip_panel_theme(&e->panel, theme);
}

#ifdef __linux__
// Only the editor touches the filesystem. Omarchy swaps the current directory on a theme change.
static void follow_desktop(Editor *e, double now) {
    if (now < e->theme_checked) return;
    e->theme_checked = now + 1;
    const char *home = getenv("HOME");
    const char *base[] = {getenv("XDG_STATE_HOME"), home, getenv("XDG_CONFIG_HOME"), home};
    const char *suffix[] = {"", "/.local/state", "", "/.config"};
    char path[PATH_ROOM];
    for (int i = 0; i < 4; i++) {
        if (!base[i] || *base[i] != '/') continue;
        if (snprintf(path, sizeof path, "%s%s/omarchy/current/theme/colors.toml", base[i], suffix[i]) >= PATH_ROOM) continue;
        unsigned long long changed = file_changed(path);
        if (!changed) continue;
        if (changed == e->palette) return;
        size_t n;
        unsigned char *bytes = file_read(path, &n);
        if (!bytes) return;
        int id = drip_panel_omarchy(&e->panel, bytes, n);
        free(bytes);
        if (id) {
            e->palette = changed;
            // Only a new instrument with no saved choice follows automatically.
            int unset = -1;
            if (atomic_compare_exchange_strong(&e->drip->theme, &unset, id)) editor_theme(e, id);
        }
        return;
    }
}
#endif

static void editor_rule(Editor *e, int id, int value) {
    if (e) drip_panel_setting(&e->panel, id, value);
}

// Another skin or setting is a change to the project, though not one a host can automate.
static void unsaved(Steinberg_Vst_IComponentHandler *h) {
    Steinberg_Vst_IComponentHandler2 *more = NULL;
    if (!h || h->lpVtbl->queryInterface(h, Steinberg_Vst_IComponentHandler2_iid, (void **)&more) != OK || !more) return;
    more->lpVtbl->setDirty(more, 1);
    more->lpVtbl->release(more);
}

// ---- files

enum { F_BOOK = 2 };

// What the panel writes in a file of that kind, or NULL. Free it.
static unsigned char *give(Editor *e, int kind, size_t *length) {
    uint8_t none[1];
    *length = drip_panel_give(&e->panel, kind, none, 0);
    unsigned char *bytes = *length ? malloc(*length) : NULL;
    if (bytes && drip_panel_give(&e->panel, kind, bytes, *length) == *length) return bytes;
    free(bytes);
    return NULL;
}

// A name that every system takes, for whatever the sound is called.
static void file_name(Editor *e, int kind, char out[64]) {
    char name[56];
    uint32_t n = drip_panel_file_name(&e->panel, kind, (uint8_t *)name, sizeof name - 1);
    name[n] = 0;
    for (uint32_t i = 0; i < n; i++) if (name[i] < 32 || name[i] > 126 || strchr("/\\:*?\"<>|", name[i])) name[i] = ' ';
    // A name that starts with one of these is hidden, or looks like a command's option.
    snprintf(out, 64, "%s%s", strchr(".- ", name[0]) ? "drip " : "", name);
}

// The panel and the file have the same sounds now. Takes `bytes`.
static void book_same(Editor *e, unsigned char *bytes, size_t length, unsigned long long changed) {
    unsigned char *copy = bytes ? malloc(length) : NULL;
    if (copy) memcpy(copy, bytes, length);
    book_share(copy, copy ? length : 0, changed);
    free(e->base);
    e->base = bytes, e->base_length = bytes ? length : 0, e->book = changed;
    e->broken = false;
}

// Your own sounds are one file that every drip of yours shares. This brings in what is new in it,
// and what changed here since the last time stays.
static void book_load(Editor *e, const char *path) {
    unsigned long long changed = file_changed(path);
    if (changed == e->book) return;
    e->book = changed;
    size_t n;
    unsigned char *bytes = file_read(path, &n);
    if (bytes && drip_panel_merge(&e->panel, e->base ? e->base : bytes, e->base_length, bytes, n) >= 0) return book_same(e, bytes, n, changed);
    e->broken = changed != 0;
    free(bytes);
}

static void book_save(Editor *e) {
    char path[PATH_ROOM], aside[PATH_ROOM], name[32] = "sounds broken.drip";
    e->unsaved = true; // until it worked
    if (!book_path(path)) return;
    book_load(e, path);
    // Someone may still save what is in a broken file, so it moves out of the way.
    for (int i = 2; e->broken && i < 100; i++) {
        if (file_own(aside, NULL, name) && file_move(path, aside)) e->broken = false;
        snprintf(name, sizeof name, "sounds broken %d.drip", i);
    }
    size_t n;
    unsigned char *bytes = give(e, F_BOOK, &n);
    if (!bytes) return;
    if (e->broken || !file_replace(path, bytes, n)) return book_share(bytes, n, e->book); // for now only this program has it
    e->unsaved = false;
    book_same(e, bytes, n, file_changed(path));
}

// Another drip that is open may have saved a sound.
static void book_follow(Editor *e, double now) {
    char path[PATH_ROOM];
    if (now < e->looked + 2) return;
    e->looked = now;
    if (e->unsaved) book_save(e);
    else if (!drip_panel_typing(&e->panel) && book_path(path)) book_load(e, path);
}

// A dragged file has to stay after the drag, as nobody says when a host has read it.
static void drag_out(Editor *e, int kind) {
    char name[64], path[PATH_ROOM];
    size_t n;
    unsigned char *bytes = give(e, kind, &n);
    file_name(e, kind, name);
    if (bytes && file_own(path, "dragged", name) && file_replace(path, bytes, n)) window_drag(e->window, path);
    free(bytes);
}

// Passes what happened on the panel to the host and to the sound.
static void editor_drain(Editor *e) {
    Drip *d = e->drip;
    Steinberg_Vst_IComponentHandler *h = d->handler;
    bool quiet = false, book = false; // whether something changed that a host can't automate
    int drag = 0;
    float out[2];
    for (int kind; (kind = drip_panel_poll(&e->panel, out, 2)) != 0;) {
        int id = (int)out[0];
        if (kind == 2 || kind == 3 || kind == 17) {
            unsigned in = atomic_load(&d->note_in);
            if (!atomic_load(&d->active) || in - atomic_load(&d->note_out) >= NOTES) continue;
            d->notes[in % NOTES].note = kind == 17 ? BEND : id;
            d->notes[in % NOTES].velocity = kind == 3 ? 0 : out[1];
            atomic_store_explicit(&d->note_in, in + 1, memory_order_release);
            continue;
        }
        if (kind == 6) atomic_store(&d->skin, id), quiet = true;
        if (kind == 18) atomic_store(&d->theme, id), quiet = true;
        if (kind == 7 && id >= 0 && id < SETTINGS) rule(d, id, (int)out[1]), quiet = true;
        if (kind == 8) atomic_store(&d->learn, id);
        if (kind == 11) e->wish = 1;
        if (kind == 12) e->wish = 1 + id;
        if (kind == 13) drag = id;
        if (kind == 14) book = true;
        int slot = kind == 1 || kind == 4 || kind == 5 ? id : kind == 10 || kind == 15 || kind == 16 ? id + PARAMS : -1;
        if (id < 0 || slot < 0 || slot >= (kind < 10 ? PARAMS : SLOTS)) continue;
        bool moves = kind == 1 || kind == 10, begins = kind == 4 || kind == 15;
        if (moves) change(d, slot, clean(out[1]));
        if (known(id_of(slot)) < 0) {
            quiet = quiet || moves;
            continue;
        }
        uint32_t bit = 1u << (slot % 32), *held = &e->held[slot / 32];
        bool holds = *held & bit;
        if (begins) *held |= bit;
        else if (!moves) *held &= ~bit;
        if (!h) continue;
        if (!holds && (begins || moves)) h->lpVtbl->beginEdit(h, id_of(slot));
        if (moves) h->lpVtbl->performEdit(h, id_of(slot), clean(out[1]));
        if (holds ? !begins && !moves : moves) h->lpVtbl->endEdit(h, id_of(slot));
    }
    if (quiet) unsaved(h);
    if (book) book_save(e);
    if (drag && e->window) drag_out(e, drag);
    // The system's window for files would swallow the letting go of the button.
    if (e->wish && !e->pressed && e->window) {
        int kind = e->wish - 1;
        char name[64] = "";
        e->wish = 0;
        if (kind) file_name(e, kind, name);
        window_ask(e->window, kind, name);
    }
}

void editor_file(Editor *e, int kind, const char *path) {
    size_t n;
    unsigned char *bytes = kind ? give(e, kind, &n) : file_read(path, &n);
    if (bytes && kind) {
        // Not every system adds the ending.
        char name[64], whole[PATH_ROOM + 8];
        file_name(e, kind, name);
        const char *end = strrchr(name, '.'), *slash = strrchr(path, '/');
        snprintf(whole, sizeof whole, "%s%s", path, end && !strchr(slash ? slash : path, '.') ? end : "");
        file_write(strcmp(whole, path) && file_exists(whole) ? path : whole, bytes, n);
    } else if (bytes) {
        drip_panel_take(&e->panel, bytes, n);
    }
    free(bytes);
    editor_drain(e);
}

static void editor_fit(Editor *e) {
    int w = (int)(e->width * e->density + 0.5), h = (int)(e->height * e->density + 0.5);
    if (w > 3000) { h = (int)((double)h * 3000 / w); w = 3000; }
    if (h > 2050) { w = (int)((double)w * 2050 / h); h = 2050; }
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    if (e->front && w == e->w && h == e->h) return;
    uint32_t *front = calloc((size_t)w * (size_t)h, 4), *back = calloc((size_t)w * (size_t)h, 4);
    if (!front || !back) { free(front); free(back); return; }
    free(e->front);
    free(e->back);
    e->front = front, e->back = back, e->w = w, e->h = h;
}

void editor_density(Editor *e, double density) {
    if (density < 0.5 || density > 4) density = 1;
    e->density = density;
    editor_fit(e);
}

// Shows what came in by MIDI.
static void editor_hear(Editor *e) {
    Drip *d = e->drip;
    drip_panel_heard(&e->panel, atomic_load(&d->heard));
    if (atomic_exchange(&d->any_turned, false)) {
        for (int i = 0; i < SLOTS; i++) {
            if (atomic_exchange(&d->turned[i], false)) editor_value(e, i, atomic_load(&d->values[i]));
        }
    }
    if (atomic_exchange(&d->any_taught, false)) {
        for (int i = 0; i < SETTINGS; i++) {
            if (atomic_exchange(&d->taught[i], false)) editor_rule(e, i, atomic_load(&d->rules[i]));
        }
        unsaved(d->handler);
    }
}

Drawn editor_tick(Editor *e) {
    if (!e->front) return (Drawn){0};
    double now = window_seconds(), dt = now - e->last;
    e->last = now;
    Drip *d = e->drip;
    if (!atomic_flag_test_and_set_explicit(&d->looking, memory_order_acquire)) {
        memcpy(e->telemetry, d->telemetry, sizeof e->telemetry);
        atomic_flag_clear_explicit(&d->looking, memory_order_release);
    }
    editor_hear(e);
#ifdef __linux__
    follow_desktop(e, now);
#endif
    if (atomic_load(&d->active)) drip_panel_answered(&e->panel); // `answer` does it, at the right moment
    size_t n = (size_t)e->w * (size_t)e->h;
    int count = drip_panel_frame(&e->panel, e->front, n, e->back, n, e->w, e->h, (float)(dt > 0.05 ? 0.05 : dt < 0 ? 0 : dt), e->telemetry, TELEMETRY, e->rects, RECTS);
    if (e->window) {
        window_cursor(e->window, drip_panel_cursor(&e->panel));
        window_letters(e->window, drip_panel_typing(&e->panel));
    }
    editor_drain(e);
    book_follow(e, now);
    return (Drawn){e->front, e->w, e->h, e->rects, count};
}

Drawn editor_picture(const Editor *e) {
    static const int32_t all[4] = {0, 0, 1 << 16, 1 << 16};
    return e->front ? (Drawn){e->front, e->w, e->h, all, 1} : (Drawn){0};
}

void editor_pointer(Editor *e, int kind, double x, double y, double delta, int fine) {
    x *= WIDTH, y *= HEIGHT;
    if (kind == POINTER_DOWN) e->pressed = true;
    if (kind == POINTER_UP) e->pressed = false;
    if (kind == POINTER_DOWN) {
        double now = window_seconds();
        bool again = now - e->down_at < 0.32 && fabs(x - e->x) + fabs(y - e->y) < 14;
        e->down_at = again ? 0 : now;
        e->x = x, e->y = y;
        if (again) kind = POINTER_DOUBLE;
    }
    drip_panel_pointer(&e->panel, kind, (float)x, (float)y, (float)delta, fine);
    editor_drain(e);
}

void editor_blur(Editor *e) {
    e->pressed = false;
    drip_panel_blur(&e->panel);
    editor_drain(e);
}

static Result editor_query(Editor *e, const Steinberg_TUID iid, void **out) {
    if (!out) return Steinberg_kInvalidArgument;
    *out = NULL;
    if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPlugView_iid)) *out = &e->view;
#ifndef __APPLE__
    else if (same(iid, Steinberg_IPlugViewContentScaleSupport_iid)) *out = &e->scale;
#endif
    if (!*out) return Steinberg_kNoInterface;
    atomic_fetch_add(&e->refs, 1);
    return OK;
}

static void view_shut(Editor *e) {
    if (!e->window) return;
    editor_blur(e);
    window_close(e->window);
    e->window = NULL;
    atomic_store(&e->drip->learn, -1); // nobody is left to see it
}

static uint32_t editor_release(Editor *e) {
    uint32_t left = atomic_fetch_sub(&e->refs, 1) - 1;
    if (left == 0) {
        view_shut(e);
        if (e->unsaved) book_save(e);
        if (e->drip->editor == e) e->drip->editor = NULL;
        drip_release(e->drip);
        free(e->front);
        free(e->back);
        free(e->base);
        free(e);
    }
    return left;
}

static Result CALL view_query(void *p, const Steinberg_TUID iid, void **out) { return editor_query(OF(Editor, view, p), iid, out); }
static Steinberg_uint32 CALL view_add(void *p) { return atomic_fetch_add(&OF(Editor, view, p)->refs, 1) + 1; }
static Steinberg_uint32 CALL view_release(void *p) { return editor_release(OF(Editor, view, p)); }
static Result CALL view_supports(void *p, Steinberg_FIDString type) { (void)p; return type && strcmp(type, WINDOW_TYPE) == 0 ? OK : NO; }

static Result CALL view_attached(void *p, void *parent, Steinberg_FIDString type) {
    Editor *e = OF(Editor, view, p);
    if (!parent || e->window || view_supports(p, type) != OK) return NO;
    void *loop = NULL;
#ifdef __linux__
    if (e->frame) e->frame->lpVtbl->queryInterface(e->frame, Steinberg_Linux_IRunLoop_iid, &loop);
#endif
    editor_fit(e);
    e->last = window_seconds();
    e->window = window_open(e, parent, loop, e->width, e->height);
    return e->window ? OK : NO;
}

static Result CALL view_removed(void *p) { view_shut(OF(Editor, view, p)); return OK; }
static Result CALL view_wheel(void *p, float by) { (void)p, (void)by; return NO; }

// Letters go where the panel waits for them, or else play its keyboard. The space bar stays with
// the host, which starts its song.
int editor_key(Editor *e, int c, int shift, int shortcut, int down) {
    if (c >= 'A' && c <= 'Z') c += 32;
    int used = 0;
    if (shortcut) {
        if (c > 0 && c < 27) c += 96; // some hosts send ctrl and z as the letter 26
        used = c == 'z' || c == 'y';
        if (used && down) drip_panel_command(&e->panel, c == 'y' || shift);
    } else {
        // While it waits, a sign it can't write must not play a note.
        used = down && c > 0 && c < 127 && (drip_panel_type(&e->panel, c) || (c > 32 && drip_panel_typing(&e->panel)));
        if (!used && c > 32 && c < 127) used = drip_panel_key(&e->panel, c, down);
    }
    editor_drain(e);
    return used;
}

static Result view_key(Editor *e, Steinberg_char16 key, Steinberg_int16 code, Steinberg_int16 mods, int down) {
    // Keys without a letter have a number of their own.
    int c = code == 1 ? 8 : code == 4 || code == 19 ? 13 : code == 6 ? 27 : code == 7 ? ' ' : key;
    if (mods & ~5) return NO; // anything but shift, and ctrl or cmd, is for the host
    return editor_key(e, c, mods & 1, mods & 4, down) ? OK : NO;
}

static Result CALL view_key_down(void *p, Steinberg_char16 key, Steinberg_int16 code, Steinberg_int16 mods) { return view_key(OF(Editor, view, p), key, code, mods, 1); }
static Result CALL view_key_up(void *p, Steinberg_char16 key, Steinberg_int16 code, Steinberg_int16 mods) { return view_key(OF(Editor, view, p), key, code, mods, 0); }

static Result CALL view_size(void *p, struct Steinberg_ViewRect *r) {
    Editor *e = OF(Editor, view, p);
    if (!r) return Steinberg_kInvalidArgument;
    *r = (struct Steinberg_ViewRect){0, 0, e->width, e->height};
    return OK;
}

static Result CALL view_on_size(void *p, struct Steinberg_ViewRect *r) {
    Editor *e = OF(Editor, view, p);
    if (!r || r->right <= r->left || r->bottom <= r->top) return Steinberg_kInvalidArgument;
    e->drip->width = e->width = r->right - r->left;
    e->drip->height = e->height = r->bottom - r->top;
    editor_fit(e);
    if (e->window) window_resize(e->window, e->width, e->height);
    return OK;
}

static Result CALL view_focus(void *p, Steinberg_TBool on) {
    if (!on) editor_blur(OF(Editor, view, p));
    return OK;
}

static Result CALL view_frame(void *p, struct Steinberg_IPlugFrame *frame) { OF(Editor, view, p)->frame = frame; return OK; }
static Result CALL view_can_resize(void *p) { (void)p; return OK; }

static Result CALL view_constrain(void *p, struct Steinberg_ViewRect *r) {
    (void)p;
    if (!r) return Steinberg_kInvalidArgument;
    int w = r->right - r->left, h = r->bottom - r->top;
    if (w > h * WIDTH / HEIGHT) w = h * WIDTH / HEIGHT;
    if (w < 600) w = 600;
    if (w > 3000) w = 3000;
    r->right = r->left + w;
    r->bottom = r->top + (w * HEIGHT + WIDTH / 2) / WIDTH;
    return OK;
}

static Steinberg_IPlugViewVtbl VIEW = {
    view_query, view_add, view_release, view_supports, view_attached, view_removed, view_wheel, view_key_down, view_key_up,
    view_size, view_on_size, view_focus, view_frame, view_can_resize, view_constrain,
};

static Result CALL scale_query(void *p, const Steinberg_TUID iid, void **out) { return editor_query(OF(Editor, scale, p), iid, out); }
static Steinberg_uint32 CALL scale_add(void *p) { return atomic_fetch_add(&OF(Editor, scale, p)->refs, 1) + 1; }
static Steinberg_uint32 CALL scale_release(void *p) { return editor_release(OF(Editor, scale, p)); }

static Result CALL scale_set(void *p, float factor) {
    Editor *e = OF(Editor, scale, p);
    if (!(factor >= 0.5f && factor <= 4)) return NO;
    if (e->drip->width) return OK; // the person has already picked a size
    e->width = (int)(1080 * factor);
    e->height = (int)(738 * factor);
    editor_fit(e);
    if (e->window && e->frame) {
        struct Steinberg_ViewRect r = {0, 0, e->width, e->height};
        e->frame->lpVtbl->resizeView(e->frame, (struct Steinberg_IPlugView *)&e->view, &r);
    }
    return OK;
}

static Steinberg_IPlugViewContentScaleSupportVtbl SCALE = {scale_query, scale_add, scale_release, scale_set};

static struct Steinberg_IPlugView *CALL controller_view(void *p, Steinberg_FIDString name) {
    Drip *d = OF(Drip, controller, p);
    if (!name || strcmp(name, "editor") != 0) return NULL;
    Editor *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->view = &VIEW;
    e->scale = &SCALE;
    atomic_init(&e->refs, 1);
    e->drip = d;
    atomic_fetch_add(&d->refs, 1);
    e->density = 1;
    e->width = d->width ? d->width : 1080;
    e->height = d->height ? d->height : 738;
    drip_panel_init(&e->panel);
    char path[PATH_ROOM];
    if (book_path(path)) book_load(e, path); // first, as the project may play one of those
    for (float out[2]; drip_panel_poll(&e->panel, out, 2);) {} // that was nobody's doing
    for (int i = 0; i < SLOTS; i++) editor_value(e, i, atomic_load(&d->values[i]));
    editor_skin(e, atomic_load(&d->skin));
    editor_theme(e, atomic_load(&d->theme));
    for (int i = 0; i < SETTINGS; i++) editor_rule(e, i, atomic_load(&d->rules[i]));
    drip_panel_link(&e->panel, 0, 0, 0);
    d->editor = e;
    return (struct Steinberg_IPlugView *)&e->view;
}

// ---- the factory

static Result CALL factory_query(void *p, const Steinberg_TUID iid, void **out) {
    if (!out) return Steinberg_kInvalidArgument;
    bool mine = same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPluginFactory_iid) || same(iid, Steinberg_IPluginFactory2_iid) || same(iid, Steinberg_IPluginFactory3_iid);
    *out = mine ? p : NULL;
    return mine ? OK : Steinberg_kNoInterface;
}
static Steinberg_uint32 CALL factory_count(void *p) { (void)p; return 1; }

static Result CALL factory_info(void *p, struct Steinberg_PFactoryInfo *info) {
    (void)p;
    if (!info) return Steinberg_kInvalidArgument;
    memset(info, 0, sizeof *info);
    strcpy(info->vendor, "drip");
    info->flags = Steinberg_PFactoryInfo_FactoryFlags_kUnicode;
    return OK;
}

static i32 CALL factory_classes(void *p) { (void)p; return 1; }

static Result CALL factory_class(void *p, i32 index, struct Steinberg_PClassInfo *info) {
    (void)p;
    if (index != 0 || !info) return Steinberg_kInvalidArgument;
    memset(info, 0, sizeof *info);
    memcpy(info->cid, DRIP_ID, 16);
    info->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
    strcpy(info->category, "Audio Module Class");
    strcpy(info->name, "drip");
    return OK;
}

static Result CALL factory_class2(void *p, i32 index, struct Steinberg_PClassInfo2 *info) {
    (void)p;
    if (index != 0 || !info) return Steinberg_kInvalidArgument;
    memset(info, 0, sizeof *info);
    memcpy(info->cid, DRIP_ID, 16);
    info->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
    strcpy(info->category, "Audio Module Class");
    strcpy(info->name, "drip");
    strcpy(info->subCategories, "Instrument|Synth");
    strcpy(info->vendor, "drip");
    strcpy(info->version, DRIP_VERSION);
    strcpy(info->sdkVersion, "VST 3.7.9");
    return OK;
}

static Result CALL factory_class_wide(void *p, i32 index, struct Steinberg_PClassInfoW *info) {
    (void)p;
    if (index != 0 || !info) return Steinberg_kInvalidArgument;
    memset(info, 0, sizeof *info);
    memcpy(info->cid, DRIP_ID, 16);
    info->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
    strcpy(info->category, "Audio Module Class");
    wide(info->name, "drip", 64);
    strcpy(info->subCategories, "Instrument|Synth");
    wide(info->vendor, "drip", 64);
    wide(info->version, DRIP_VERSION, 64);
    wide(info->sdkVersion, "VST 3.7.9", 64);
    return OK;
}

static Result CALL factory_create(void *p, Steinberg_FIDString cid, Steinberg_FIDString iid, void **out) {
    (void)p;
    if (!out) return Steinberg_kInvalidArgument;
    *out = NULL;
    if (!cid || !iid || !same(cid, DRIP_ID)) return Steinberg_kNoInterface;
    Drip *d = calloc(1, sizeof *d);
    if (!d) return Steinberg_kOutOfMemory;
    d->engine = calloc(1, sizeof *d->engine);
    d->ears = calloc(1, sizeof *d->ears);
    if (!d->engine || !d->ears) { free(d->engine); free(d->ears); free(d); return Steinberg_kOutOfMemory; }
    d->component = &COMPONENT;
    d->processor = &PROCESSOR;
    d->controller = &CONTROLLER;
    d->midi = &MIDI;
    d->needs = &NEEDS;
    d->units = &UNITS;
    atomic_init(&d->refs, 1);
    atomic_init(&d->theme, -1);
    atomic_flag_clear(&d->looking);
    d->rate = 48000;
    float row[PARAMS];
    drip_preset(0, row, PARAMS);
    for (int i = 0; i < SLOTS; i++) atomic_init(&d->values[i], i < PARAMS ? row[i] : drip_deep_rest(i - PARAMS));
    char name[64];
    for (int i = 0; i < DEEP; i++) if (*name_of(PARAMS + i, name)) d->named[d->names++] = (short)i;
    for (int i = 0; i < SETTINGS; i++) atomic_init(&d->rules[i], drip_setting_rest(i));
    atomic_init(&d->learn, -2);
    wake(d);
    Result r = drip_query(d, iid, out);
    drip_release(d);
    return r;
}

static Result CALL factory_host(void *p, struct Steinberg_FUnknown *host) { (void)p, (void)host; return OK; }

static Steinberg_IPluginFactory3Vtbl FACTORY = {
    factory_query, factory_count, factory_count, factory_info, factory_classes, factory_class,
    factory_create, factory_class2, factory_class_wide, factory_host,
};
static struct Steinberg_IPluginFactory3 the_factory = {&FACTORY};

EXPORT struct Steinberg_IPluginFactory *CALL GetPluginFactory(void) { return (struct Steinberg_IPluginFactory *)&the_factory; }

// ---- for the other formats

void drip_is_inner(Steinberg_Vst_IComponent *component) { OF(Drip, component, component)->inner = true; }
void drip_hush(Steinberg_Vst_IComponent *component) { wake(OF(Drip, component, component)); }
bool drip_carries_midi(uint32_t id) { return is_midi(id); }
void drip_put(Steinberg_Vst_IComponent *component, uint32_t id, double value) {
    Drip *d = OF(Drip, component, component);
    int slot = known(id);
    if (slot < 0) return;
    change(d, slot, clean(value));
    atomic_store(&d->turned[slot], true);
    atomic_store(&d->any_turned, true);
}
void drip_pick(Steinberg_Vst_IComponent *component, double value) {
    Drip *d = OF(Drip, component, component);
    wake(d);
    turn(d, NULL, 0, DRIP_PICK, value);
    hear(d, NULL, 0);
}
void drip_unload(void) { book_share(NULL, 0, 0); }

#if defined(_WIN32)
EXPORT bool InitDll(void) { return true; }
EXPORT bool ExitDll(void) { book_share(NULL, 0, 0); return true; }
#elif defined(__APPLE__)
EXPORT bool bundleEntry(void *bundle) { (void)bundle; return true; }
EXPORT bool bundleExit(void) { book_share(NULL, 0, 0); return true; }
#else
EXPORT bool ModuleEntry(void *module) { (void)module; return true; }
EXPORT bool ModuleExit(void) { book_share(NULL, 0, 0); return true; }
#endif
