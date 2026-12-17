/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include "audio_elf.h"
#include "audio_wire.h"
#ifndef SONIC_INTERNAL
#define SONIC_INTERNAL
#endif
#include "third_party/sonic/sonic.h"
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <time.h>

#define CM_BLOCK 1024
#define CM_CHANNELS 32
#define CM_CLASSES 16
#define CM_STREAMS 32
#define CM_PATCHES 96
#define CM_SEGMENTS 128

typedef int (*cm_write_fn)(void *, const void *, size_t, size_t *);
typedef int (*cm_position_fn)(void *, uint64_t *, struct timespec *);
typedef int (*cm_render_fn)(void *, uint64_t *);
typedef int (*cm_control_fn)(void *);
typedef ssize_t (*cm_outer_write_fn)(void *, const void *, size_t);

struct cm_properties { uint32_t sample_rate, channel_mask, format; };
struct cm_dispatch { size_t field, slot; };
struct cm_token { unsigned kind; size_t field, slot; };
struct cm_patch { uintptr_t *slot, original, replacement; atomic_bool live; };
struct cm_class {
    uintptr_t *vptr;
    cm_write_fn write;
    cm_position_fn position;
    cm_render_fn render;
    cm_control_fn flush;
};
struct cm_segment { uint64_t physical, logical; double speed; };
struct cm_stream {
    void *hal;
    struct cm_class *type;
    struct cm_properties properties;
    unsigned channels, sample_bytes, frame_bytes;
    pthread_mutex_t lock;
    void *sonic;
    double speed;
    bool processing;
    uint64_t physical, logical;
    struct cm_segment segments[CM_SEGMENTS];
    unsigned segment_count;
    bool anchor_pending;
    double pending_speed;
    size_t pending, sent;
    atomic_uint_fast64_t processed_calls, bypass_calls, processed_input, processed_output;
    atomic_uint_fast64_t bypass_frames, resets, standbys, flushes, sonic_created;
    atomic_uint_fast64_t positions, raw_position, mapped_position, raw_stamp, mapped_stamp;
    atomic_int position_result;
    float input[CM_BLOCK * CM_CHANNELS], output[CM_BLOCK * CM_CHANNELS];
    unsigned char pcm[CM_BLOCK * CM_CHANNELS * sizeof(float)];
};
struct cm_sonic_api {
    sonicStream (*create)(int, int);
    void (*destroy)(sonicStream);
    void (*speed)(sonicStream, float);
    void (*pitch)(sonicStream, float);
    void (*rate)(sonicStream, float);
    void (*quality)(sonicStream, int);
    int (*write)(sonicStream, const float *, int);
    int (*read)(sonicStream, float *, int);
    int (*available)(sonicStream);
    int (*flush)(sonicStream);
};

static struct cm_sonic_api cm_sonic;
static pthread_mutex_t cm_lock = PTHREAD_MUTEX_INITIALIZER;
static struct cm_patch cm_patches[CM_PATCHES];
static struct cm_class cm_classes[CM_CLASSES];
static struct cm_stream *cm_streams[CM_STREAMS];
static atomic_uint cm_patch_count, cm_class_count, cm_stream_count;
static atomic_bool cm_installed;
static atomic_uint_fast64_t cm_calls, cm_logical, cm_physical, cm_errors, cm_unsupported;
static atomic_uint_fast64_t cm_observed;
static int cm_fd = -1;
static atomic_int cm_open_error, cm_get_error, cm_report_error;
static uintptr_t cm_stream_write, cm_sink_write, cm_standby;
static uintptr_t cm_stream_table, cm_sink_table;
static size_t cm_stream_table_size, cm_sink_table_size;
static struct cm_properties (*cm_properties_fn)(const void *);
static struct cm_dispatch cm_stream_dispatch, cm_sink_dispatch;
static struct cm_dispatch cm_position_dispatch, cm_render_dispatch, cm_flush_dispatch;
static char cm_test_text[512];
static int cm_test_failures = -1;

static int cm_hook_write(void *, const void *, size_t, size_t *);
static int cm_hook_position(void *, uint64_t *, struct timespec *);
static int cm_hook_render(void *, uint64_t *);
static int cm_hook_flush(void *);
static ssize_t cm_hook_stream(void *, const void *, size_t);
static ssize_t cm_hook_sink(void *, const void *, size_t);
static int cm_hook_standby(void *);

static uintptr_t cm_address(const void *pointer)
{
    return (uintptr_t)pointer & UINT64_C(0x00ffffffffffffff);
}

static int cm_mapping(uintptr_t address, size_t size, int *protection)
{
    char line[PATH_MAX + 256], mode[8];
    unsigned long begin, end;
    FILE *maps = fopen("/proc/self/maps", "re");
    int result = -EFAULT;

    address = cm_address((void *)address);
    if (!maps) return -errno;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%lx-%lx %7s", &begin, &end, mode) != 3 ||
            address < begin || address >= end || size > end - address)
            continue;
        *protection = (mode[0] == 'r' ? PROT_READ : 0) |
                      (mode[1] == 'w' ? PROT_WRITE : 0) |
                      (mode[2] == 'x' ? PROT_EXEC : 0);
        result = 0;
        break;
    }
    fclose(maps);
    return result;
}

/* Follow the wrapper's HAL pointer through its indirect call; no class offsets
 * or ASLR addresses are baked into the service hook. */
static int cm_dispatch(uintptr_t function, size_t size, struct cm_dispatch *out)
{
    struct cm_token registers[32] = {{0}};
    const uint32_t *code = (const void *)function;
    int protection;
    registers[0].kind = 1;
    if (!size || size % 4 || cm_mapping(function, size, &protection) ||
        !(protection & PROT_EXEC)) return -ENOEXEC;
    for (size_t i = 0; i < size / 4; i++) {
        uint32_t op = code[i];
        unsigned rd = op & 31, rn = (op >> 5) & 31;
        if ((op & UINT32_C(0xffe0ffe0)) == UINT32_C(0xaa0003e0)) {
            registers[rd] = registers[(op >> 16) & 31];
        } else if ((op & UINT32_C(0xffc00000)) == UINT32_C(0xf9400000)) {
            size_t offset = ((op >> 10) & 4095) * sizeof(uintptr_t);
            struct cm_token token = {0};
            if (registers[rn].kind == 1) {
                token.kind = 2; token.field = offset;
            } else if (registers[rn].kind == 2 && !offset) {
                token.kind = 3; token.field = registers[rn].field;
            } else if (registers[rn].kind == 3) {
                token.kind = 4; token.field = registers[rn].field; token.slot = offset;
            }
            registers[rd] = token;
        } else if ((op & UINT32_C(0xfffffc1f)) == UINT32_C(0xd63f0000)) {
            struct cm_token call = registers[rn];
            if (call.kind == 4 && registers[0].kind == 2 &&
                call.field == registers[0].field && call.field < 512 &&
                call.slot < 4096 && !(call.field % sizeof(void *))) {
                out->field = call.field; out->slot = call.slot;
                return 0;
            }
            memset(registers, 0, sizeof(*registers) * 19);
        } else if ((op & UINT32_C(0xfc000000)) == UINT32_C(0x94000000)) {
            memset(registers, 0, sizeof(*registers) * 19);
        } else if ((op & UINT32_C(0x1f800000)) == UINT32_C(0x12800000) ||
                   (op & UINT32_C(0x1f000000)) == UINT32_C(0x11000000) ||
                   (op & UINT32_C(0xfff00000)) == UINT32_C(0xd5300000)) {
            registers[rd] = (struct cm_token){0};
        }
        registers[31] = (struct cm_token){0};
    }
    return -ENOTSUP;
}

/* Caller serializes page protection changes, including neighboring slots. */
static int cm_store_slot(uintptr_t *slot, uintptr_t expected, uintptr_t value)
{
    int protection, result;
    long page_size = sysconf(_SC_PAGESIZE);
    uintptr_t page;
    if (page_size <= 0 || (uintptr_t)slot % sizeof(*slot)) return -EINVAL;
    result = cm_mapping((uintptr_t)slot, sizeof(*slot), &protection);
    if (result || !(protection & PROT_READ) || (protection & PROT_EXEC))
        return result ? result : -EACCES;
    page = (uintptr_t)slot & ~((uintptr_t)page_size - 1);
    if (!(protection & PROT_WRITE) &&
        mprotect((void *)page, page_size, protection | PROT_WRITE)) return -errno;
    result = __atomic_compare_exchange_n(slot, &expected, value, false,
                                         __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -ESTALE;
    if (!(protection & PROT_WRITE) && mprotect((void *)page, page_size, protection))
        result = -errno;
    return result;
}

static int cm_patch(uintptr_t *slot, uintptr_t expected, uintptr_t replacement)
{
    struct cm_patch *patch = NULL;
    for (unsigned i = 0; i < cm_patch_count; i++)
        if (cm_patches[i].slot == slot) { patch = &cm_patches[i]; break; }
    if (patch && patch->live)
        return patch->original == expected && patch->replacement == replacement ? 0 : -ESTALE;
    if (!patch) {
        if (cm_patch_count == CM_PATCHES) return -ENOSPC;
        patch = &cm_patches[cm_patch_count++];
        *patch = (struct cm_patch){slot, expected, replacement, false};
    }
    int result = cm_store_slot(slot, expected, replacement);
    patch->live = __atomic_load_n(slot, __ATOMIC_ACQUIRE) == replacement;
    return result;
}

static int cm_patch_symbol(uintptr_t table, size_t size, uintptr_t original,
                           uintptr_t replacement)
{
    int protection;
    unsigned found = 0;
    if (!table || !size || size % sizeof(uintptr_t) ||
        cm_mapping(table, size, &protection) || !(protection & PROT_READ)) return -ENOEXEC;
    for (size_t i = 0; i < size / sizeof(uintptr_t); i++) {
        uintptr_t *slot = (uintptr_t *)table + i;
        if (__atomic_load_n(slot, __ATOMIC_ACQUIRE) != original) continue;
        int result = cm_patch(slot, original, replacement);
        if (result) return result;
        found++;
    }
    return found ? 0 : -ENOENT;
}

static int cm_sonic_load(void)
{
    if (cm_sonic.flush) return 0;
    cm_sonic = (struct cm_sonic_api){
        .create = sonicCreateStream, .destroy = sonicDestroyStream,
        .speed = sonicSetSpeed, .pitch = sonicSetPitch, .rate = sonicSetRate,
        .quality = sonicSetQuality, .write = sonicWriteFloatToStream,
        .read = sonicReadFloatFromStream, .available = sonicSamplesAvailable,
        .flush = sonicFlushStream,
    };
    return 0;
}

static int cm_wire(struct cm_audio_wire *wire)
{
    memset(wire, 0, sizeof(*wire));
    if (cm_fd < 0) {
        cm_fd = open("/dev/madeinheaven", O_RDONLY | O_CLOEXEC);
        cm_open_error = cm_fd < 0 ? errno : 0;
        if (cm_fd < 0) return -errno;
    }
    if (ioctl(cm_fd, CM_AUDIO_GET, wire)) {
        cm_get_error = errno;
        return -errno;
    }
    cm_get_error = 0;
    return wire->version == CM_AUDIO_ABI && wire->denominator ? 0 : -EPROTO;
}

static int cm_report(void)
{
    struct cm_audio_wire wire = {
        .version = CM_AUDIO_ABI,
        .flags = atomic_load(&cm_installed) ? CM_AUDIO_ATTACHED : 0,
        .calls = atomic_load(&cm_calls), .logical_frames = atomic_load(&cm_logical),
        .physical_frames = atomic_load(&cm_physical), .errors = atomic_load(&cm_errors),
        .unsupported = atomic_load(&cm_unsupported), .streams = cm_stream_count,
    };
    int result = cm_fd < 0 ? EBADF : (ioctl(cm_fd, CM_AUDIO_REPORT, &wire) ? errno : 0);
    cm_report_error = result;
    return -result;
}

static int cm_resolve(void)
{
    size_t size;
    uintptr_t function;
    int result;
    cm_stream_write = cm_process_symbol(getpid(), NULL,
        "_ZN7android14AudioStreamOut5writeEPKvm", &size, NULL);
    if (!cm_stream_write || (result = cm_dispatch(cm_stream_write, size, &cm_stream_dispatch)))
        return cm_stream_write ? result : -ENOENT;
    cm_sink_write = cm_process_symbol(getpid(), NULL,
        "_ZN7android18AudioStreamOutSink5writeEPKvm", &size, NULL);
    if (!cm_sink_write || (result = cm_dispatch(cm_sink_write, size, &cm_sink_dispatch)))
        return cm_sink_write ? result : -ENOENT;
#define CM_DISPATCH(name, target) do { \
    function = cm_process_symbol(getpid(), NULL, name, &size, NULL); \
    if (!function) return -ENOENT; \
    result = cm_dispatch(function, size, &target); \
    if (result) return result; \
    if (target.field != cm_stream_dispatch.field) return -EPROTO; \
} while (0)
    CM_DISPATCH("_ZN7android14AudioStreamOut23getPresentationPositionEPmP8timespec",
                cm_position_dispatch);
    CM_DISPATCH("_ZN7android14AudioStreamOut17getRenderPositionEPm", cm_render_dispatch);
    CM_DISPATCH("_ZN7android14AudioStreamOut5flushEv", cm_flush_dispatch);
#undef CM_DISPATCH
    cm_properties_fn = (void *)cm_process_symbol(getpid(), NULL,
        "_ZNK7android14AudioStreamOut18getAudioPropertiesEv", NULL, NULL);
    cm_standby = cm_process_symbol(getpid(), NULL,
        "_ZN7android14AudioStreamOut7standbyEv", NULL, NULL);
    cm_stream_table = cm_process_symbol(getpid(), NULL, "_ZTVN7android14AudioStreamOutE",
                                       &cm_stream_table_size, NULL);
    cm_sink_table = cm_process_symbol(getpid(), NULL, "_ZTVN7android18AudioStreamOutSinkE",
                                     &cm_sink_table_size, NULL);
    if (!cm_properties_fn || !cm_standby || !cm_stream_table || !cm_sink_table ||
        cm_stream_dispatch.slot != cm_sink_dispatch.slot ||
        cm_stream_dispatch.slot == cm_position_dispatch.slot ||
        cm_position_dispatch.slot == cm_render_dispatch.slot ||
        cm_render_dispatch.slot == cm_flush_dispatch.slot) return -EPROTO;
    return cm_sonic_load();
}

static unsigned cm_sample_bytes(uint32_t format)
{
    switch (format) {
    case 1: return 2; /* PCM16 */
    case 2: return 1; /* unsigned PCM8 */
    case 3: case 4: case 5: return 4; /* PCM32, 8.24, float */
    case 6: return 3; /* packed PCM24 */
    default: return 0;
    }
}

static void cm_decode(float *out, const unsigned char *in, size_t count, uint32_t format)
{
    for (size_t i = 0; i < count; i++) {
        int32_t v;
        switch (format) {
        case 1: { int16_t sample; memcpy(&sample, in + 2 * i, 2); out[i] = sample / 32768.f; break; }
        case 2: out[i] = ((int)in[i] - 128) / 128.f; break;
        case 3: memcpy(&v, in + 4 * i, 4); out[i] = v / 2147483648.f; break;
        case 4: memcpy(&v, in + 4 * i, 4); out[i] = v / 8388608.f; break;
        case 5: memcpy(out + i, in + 4 * i, 4); if (!isfinite(out[i])) out[i] = 0; break;
        default:
            v = in[3 * i] | (in[3 * i + 1] << 8) | (in[3 * i + 2] << 16);
            v = (v ^ 0x800000) - 0x800000; out[i] = v / 8388608.f; break;
        }
    }
}

static void cm_encode(unsigned char *out, const float *in, size_t count, uint32_t format)
{
    for (size_t i = 0; i < count; i++) {
        double value = isfinite(in[i]) ? fmax(-1., fmin(1., in[i])) : 0;
        int32_t sample;
        switch (format) {
        case 1: { int16_t v = (int16_t)fmax(-32768., fmin(32767., nearbyint(value * 32768.)));
                  memcpy(out + 2 * i, &v, 2); break; }
        case 2: out[i] = (uint8_t)fmax(0., fmin(255., nearbyint(value * 128. + 128.))); break;
        case 3: sample = (int32_t)fmax(-2147483648., fmin(2147483647., nearbyint(value * 2147483648.)));
                memcpy(out + 4 * i, &sample, 4); break;
        case 4: sample = (int32_t)fmax(-8388608., fmin(8388607., nearbyint(value * 8388608.)));
                memcpy(out + 4 * i, &sample, 4); break;
        case 5: memcpy(out + 4 * i, in + i, 4); break;
        default:
            sample = (int32_t)fmax(-8388608., fmin(8388607., nearbyint(value * 8388608.)));
            out[3 * i] = sample; out[3 * i + 1] = (uint32_t)sample >> 8;
            out[3 * i + 2] = (uint32_t)sample >> 16; break;
        }
    }
}

static uint64_t cm_frame_position(struct cm_stream *, uint64_t);

static void cm_segment(struct cm_stream *stream, double speed)
{
    if (!stream->segment_count)
        stream->segments[stream->segment_count++] = (struct cm_segment){0, 0, 1};
    if (stream->anchor_pending && stream->pending_speed == speed) return;
    stream->anchor_pending = false;
    if (stream->segments[stream->segment_count - 1].speed == speed)
        return;
    struct timespec stamp;
    uint64_t physical = atomic_load(&stream->raw_position);
    /* HAL counters predate injection. Source/output counts accumulated by this
     * DSO cannot serve as their absolute origin. Preserve the old reported
     * position at the native presentation boundary when changing slope. */
    uint64_t native = 0;
    if (stream->type->position(stream->hal, &native, &stamp)) {
        stream->anchor_pending = true;
        stream->pending_speed = speed;
        return;
    }
    physical = native;
    uint64_t logical = cm_frame_position(stream, physical);
    if (stream->segment_count == CM_SEGMENTS) {
        memmove(stream->segments, stream->segments + 1,
                (CM_SEGMENTS - 1) * sizeof(*stream->segments));
        stream->segment_count--;
    }
    stream->segments[stream->segment_count++] =
        (struct cm_segment){physical, logical, speed};
}

static uint64_t cm_frame_position(struct cm_stream *stream, uint64_t physical)
{
    if (!stream->segment_count) return physical;
    unsigned index = stream->segment_count - 1;
    while (index && physical < stream->segments[index].physical) index--;
    const struct cm_segment *segment = &stream->segments[index];
    long double mapped = (long double)segment->logical +
        ((long double)physical - segment->physical) * segment->speed;
    uint64_t logical = mapped <= 0 ? 0 : mapped >= UINT64_MAX ? UINT64_MAX : (uint64_t)mapped;
    if (stream->anchor_pending) {
        stream->anchor_pending = false;
        if (stream->segment_count == CM_SEGMENTS) {
            memmove(stream->segments, stream->segments + 1,
                    (CM_SEGMENTS - 1) * sizeof(*stream->segments));
            stream->segment_count--;
        }
        stream->segments[stream->segment_count++] =
            (struct cm_segment){physical, logical, stream->pending_speed};
    }
    return logical;
}

static void cm_reset_stream(struct cm_stream *stream, bool reset_position)
{
    atomic_fetch_add(&stream->resets, 1);
    if (stream->sonic) cm_sonic.destroy(stream->sonic);
    stream->sonic = NULL; stream->processing = false;
    stream->pending = stream->sent = 0;
    if (reset_position) {
        stream->physical = stream->logical = 0;
        stream->segment_count = 0;
        stream->anchor_pending = false;
    }
    stream->speed = 1;
}

static struct cm_class *cm_class_for(void *hal)
{
    uintptr_t *vptr = *(uintptr_t **)hal;
    for (unsigned i = 0; i < cm_class_count; i++)
        if (cm_classes[i].vptr == vptr) return &cm_classes[i];
    if (cm_class_count == CM_CLASSES) return NULL;
    int protection;
    size_t largest = cm_stream_dispatch.slot;
    if (largest < cm_position_dispatch.slot) largest = cm_position_dispatch.slot;
    if (largest < cm_render_dispatch.slot) largest = cm_render_dispatch.slot;
    if (largest < cm_flush_dispatch.slot) largest = cm_flush_dispatch.slot;
    if (cm_mapping((uintptr_t)vptr, largest + sizeof(uintptr_t), &protection) ||
        !(protection & PROT_READ)) return NULL;
    struct cm_class *type = &cm_classes[cm_class_count];
    *type = (struct cm_class){
        .vptr = vptr,
        .write = (void *)vptr[cm_stream_dispatch.slot / sizeof(uintptr_t)],
        .position = (void *)vptr[cm_position_dispatch.slot / sizeof(uintptr_t)],
        .render = (void *)vptr[cm_render_dispatch.slot / sizeof(uintptr_t)],
        .flush = (void *)vptr[cm_flush_dispatch.slot / sizeof(uintptr_t)],
    };
    uintptr_t functions[] = {(uintptr_t)type->write, (uintptr_t)type->position,
                              (uintptr_t)type->render, (uintptr_t)type->flush};
    for (unsigned i = 0; i < sizeof(functions) / sizeof(*functions); i++)
        if (!functions[i] || cm_mapping(functions[i], 4, &protection) ||
            !(protection & PROT_EXEC)) return NULL;
    /* Publish original entry points before any thread can reach a new hook. */
    cm_class_count++;
    int result = cm_patch(vptr + cm_position_dispatch.slot / sizeof(uintptr_t),
                          (uintptr_t)type->position, (uintptr_t)cm_hook_position);
    if (!result) result = cm_patch(vptr + cm_render_dispatch.slot / sizeof(uintptr_t),
                                   (uintptr_t)type->render, (uintptr_t)cm_hook_render);
    if (!result) result = cm_patch(vptr + cm_flush_dispatch.slot / sizeof(uintptr_t),
                                   (uintptr_t)type->flush, (uintptr_t)cm_hook_flush);
    if (!result) result = cm_patch(vptr + cm_stream_dispatch.slot / sizeof(uintptr_t),
                                   (uintptr_t)type->write, (uintptr_t)cm_hook_write);
    if (result) atomic_fetch_add(&cm_errors, 1);
    return type;
}

static struct cm_stream *cm_stream_for(void *hal)
{
    struct cm_stream *stream = NULL;
    pthread_mutex_lock(&cm_lock);
    for (unsigned i = 0; i < cm_stream_count; i++)
        if (cm_address(cm_streams[i]->hal) == cm_address(hal)) {
            stream = cm_streams[i]; goto done;
        }
    if (!atomic_load(&cm_installed) || cm_stream_count == CM_STREAMS) goto done;
    struct cm_class *type = cm_class_for(hal);
    if (!type) goto done;
    stream = calloc(1, sizeof(*stream));
    if (!stream) goto done;
    stream->hal = hal; stream->type = type; stream->speed = 1;
    pthread_mutex_init(&stream->lock, NULL);
    unsigned char wrapper[512] = {0};
    memcpy(wrapper + cm_stream_dispatch.field, &hal, sizeof(hal));
    stream->properties = cm_properties_fn(wrapper);
    stream->channels = __builtin_popcount(stream->properties.channel_mask & UINT32_C(0x3fffffff));
    stream->sample_bytes = cm_sample_bytes(stream->properties.format);
    if (!stream->channels || stream->channels > CM_CHANNELS || !stream->sample_bytes ||
        !stream->properties.sample_rate || stream->properties.sample_rate > INT_MAX) {
        stream->frame_bytes = 0; atomic_fetch_add(&cm_unsupported, 1);
    } else stream->frame_bytes = stream->channels * stream->sample_bytes;
    struct timespec stamp;
    uint64_t base = 0;
    if (!type->position(hal, &base, &stamp)) stream->physical = stream->logical = base;
    cm_segment(stream, 1);
    cm_streams[cm_stream_count++] = stream;
done:
    pthread_mutex_unlock(&cm_lock);
    return stream;
}

static struct cm_class *cm_existing_class(void *hal)
{
    struct cm_class *type = NULL;
    pthread_mutex_lock(&cm_lock);
    uintptr_t *vptr = *(uintptr_t **)hal;
    for (unsigned i = 0; i < cm_class_count; i++)
        if (cm_classes[i].vptr == vptr) { type = &cm_classes[i]; break; }
    pthread_mutex_unlock(&cm_lock);
    return type;
}

static int cm_drain(struct cm_stream *stream)
{
    for (;;) {
        if (stream->sent < stream->pending) {
            size_t written = 0, remaining = stream->pending - stream->sent;
            int result = stream->type->write(stream->hal, stream->pcm + stream->sent,
                                             remaining, &written);
            if (written > remaining) return -EPROTO;
            stream->sent += written;
            stream->physical += written / stream->frame_bytes;
            atomic_fetch_add(&cm_physical, written / stream->frame_bytes);
            atomic_fetch_add(&stream->processed_output, written / stream->frame_bytes);
            if (result) return result;
            if (!written) return -EAGAIN;
            continue;
        }
        stream->pending = stream->sent = 0;
        int available = stream->sonic ? cm_sonic.available(stream->sonic) : 0;
        if (available <= 0) return available < 0 ? -EIO : 0;
        int frames = cm_sonic.read(stream->sonic, stream->output, CM_BLOCK);
        if (frames <= 0 || frames > CM_BLOCK) return -EIO;
        cm_encode(stream->pcm, stream->output, (size_t)frames * stream->channels,
                   stream->properties.format);
        stream->pending = (size_t)frames * stream->frame_bytes;
    }
}

static int cm_hook_write(void *hal, const void *buffer, size_t bytes, size_t *written)
{
    struct cm_stream *stream = cm_stream_for(hal);
    if (!stream) {
        struct cm_class *type = cm_existing_class(hal);
        atomic_fetch_add(&cm_unsupported, 1);
        return type ? type->write(hal, buffer, bytes, written) : -ENODEV;
    }
    uint64_t call = atomic_fetch_add(&cm_calls, 1) + 1;
    struct cm_audio_wire wire;
    int result = cm_wire(&wire);
    bool enabled = !result && atomic_load(&cm_installed) && (wire.flags & CM_AUDIO_ENABLED);
    if (!written) return -EINVAL;
    *written = 0;
    pthread_mutex_lock(&stream->lock);
    if (!enabled || !stream->frame_bytes || bytes % stream->frame_bytes) {
        atomic_fetch_add(&stream->bypass_calls, 1);
        if (enabled) atomic_fetch_add(&cm_unsupported, 1);
        if (stream->processing) {
            cm_sonic.flush(stream->sonic);
            result = cm_drain(stream);
            if (result) goto done;
            cm_sonic.destroy(stream->sonic); stream->sonic = NULL;
            stream->processing = false;
        }
        cm_segment(stream, 1);
        result = stream->type->write(hal, buffer, bytes, written);
        if (stream->frame_bytes) {
            uint64_t frames = *written / stream->frame_bytes;
            stream->physical += frames; stream->logical += frames;
            atomic_fetch_add(&cm_physical, frames); atomic_fetch_add(&cm_logical, frames);
            atomic_fetch_add(&stream->bypass_frames, frames);
        }
        goto done;
    }
    /* Live reverse audio needs history; Sonic's forward PCM contract has no
     * zero or negative speed. Keep this explicit, without changing the module's
     * accepted rate values or silently substituting another positive speed. */
    if (wire.numerator <= 0) {
        atomic_fetch_add(&cm_unsupported, 1); result = -EOPNOTSUPP; goto done;
    }
    double speed = (double)wire.numerator / wire.denominator;
    atomic_fetch_add(&stream->processed_calls, 1);
    if (!stream->sonic) {
        stream->sonic = cm_sonic.create(stream->properties.sample_rate, stream->channels);
        if (!stream->sonic) { result = -ENOMEM; goto done; }
        atomic_fetch_add(&stream->sonic_created, 1);
        cm_sonic.pitch(stream->sonic, 1.f); cm_sonic.rate(stream->sonic, 1.f);
        cm_sonic.quality(stream->sonic, 1);
    }
    result = cm_drain(stream);
    if (result) goto done;
    cm_segment(stream, speed);
    stream->processing = true; stream->speed = speed;
    cm_sonic.speed(stream->sonic, (float)speed);
    while (*written < bytes) {
        size_t frames = (bytes - *written) / stream->frame_bytes;
        if (frames > CM_BLOCK) frames = CM_BLOCK;
        cm_decode(stream->input, (const unsigned char *)buffer + *written,
                   frames * stream->channels, stream->properties.format);
        if (!cm_sonic.write(stream->sonic, stream->input, (int)frames)) {
            result = -ENOMEM; break;
        }
        *written += frames * stream->frame_bytes;
        stream->logical += frames; atomic_fetch_add(&cm_logical, frames);
        atomic_fetch_add(&stream->processed_input, frames);
        result = cm_drain(stream);
        if (result) break;
    }
    /* Accepted source frames must not be retried after a later physical write
     * stalls. The pending converted PCM is retained for the next invocation. */
    if (result && *written) { atomic_fetch_add(&cm_errors, 1); result = 0; }
done:
    pthread_mutex_unlock(&stream->lock);
    if (result) atomic_fetch_add(&cm_errors, 1);
    if (!(call % 64)) cm_report();
    return result;
}

static void cm_map_stamp(struct timespec *stamp)
{
    struct cm_audio_wire wire;
    if (!stamp || cm_wire(&wire)) return;
    __int128 physical = (__int128)stamp->tv_sec * 1000000000 + stamp->tv_nsec;
    __int128 mapped = wire.virtual_ns + (physical - wire.physical_ns) *
                      wire.numerator / wire.denominator;
    if (mapped < 0 || mapped > INT64_MAX) { atomic_fetch_add(&cm_errors, 1); return; }
    stamp->tv_sec = (int64_t)mapped / 1000000000;
    stamp->tv_nsec = (int64_t)mapped % 1000000000;
}

static int cm_hook_position(void *hal, uint64_t *frames, struct timespec *stamp)
{
    struct cm_class *type = cm_existing_class(hal);
    if (!type) return -ENODEV;
    int result = type->position(hal, frames, stamp);
    if (atomic_load(&cm_installed)) {
        struct cm_stream *stream = cm_stream_for(hal);
        if (stream) {
            atomic_fetch_add(&stream->positions, 1);
            atomic_store(&stream->position_result, result);
        }
        if (!result && stream && frames) {
            pthread_mutex_lock(&stream->lock);
            atomic_store(&stream->raw_position, *frames);
            *frames = cm_frame_position(stream, *frames);
            atomic_store(&stream->mapped_position, *frames);
            pthread_mutex_unlock(&stream->lock);
        }
        if (!result && stamp) {
            if (stream) atomic_store(&stream->raw_stamp,
                (uint64_t)stamp->tv_sec * 1000000000 + stamp->tv_nsec);
            cm_map_stamp(stamp);
            if (stream) atomic_store(&stream->mapped_stamp,
                (uint64_t)stamp->tv_sec * 1000000000 + stamp->tv_nsec);
        }
    }
    return result;
}

static int cm_hook_render(void *hal, uint64_t *frames)
{
    struct cm_class *type = cm_existing_class(hal);
    if (!type) return -ENODEV;
    int result = type->render(hal, frames);
    if (!result && atomic_load(&cm_installed)) {
        struct cm_stream *stream = cm_stream_for(hal);
        if (stream && stream->frame_bytes && frames) {
            pthread_mutex_lock(&stream->lock);
            *frames = cm_frame_position(stream, *frames);
            pthread_mutex_unlock(&stream->lock);
        }
    }
    return result;
}

static int cm_hook_flush(void *hal)
{
    struct cm_class *type = cm_existing_class(hal);
    if (!type) return -ENODEV;
    int result = type->flush(hal);
    struct cm_stream *stream = cm_stream_for(hal);
    if (!result && stream) {
        atomic_fetch_add(&stream->flushes, 1);
        pthread_mutex_lock(&stream->lock); cm_reset_stream(stream, true);
        pthread_mutex_unlock(&stream->lock);
    }
    return result;
}

static ssize_t cm_hook_stream(void *self, const void *buffer, size_t bytes)
{
    atomic_fetch_add(&cm_observed, 1);
    if (atomic_load(&cm_installed)) {
        void *hal; memcpy(&hal, (unsigned char *)self + cm_stream_dispatch.field, sizeof(hal));
        if (hal && !cm_stream_for(hal)) atomic_fetch_add(&cm_errors, 1);
    }
    return ((cm_outer_write_fn)cm_stream_write)(self, buffer, bytes);
}

static ssize_t cm_hook_sink(void *self, const void *buffer, size_t frames)
{
    atomic_fetch_add(&cm_observed, 1);
    if (atomic_load(&cm_installed)) {
        void *hal; memcpy(&hal, (unsigned char *)self + cm_sink_dispatch.field, sizeof(hal));
        if (hal && !cm_stream_for(hal)) atomic_fetch_add(&cm_errors, 1);
    }
    return ((cm_outer_write_fn)cm_sink_write)(self, buffer, frames);
}

static int cm_hook_standby(void *self)
{
    int result = ((cm_control_fn)cm_standby)(self);
    if (atomic_load(&cm_installed)) {
        void *hal; memcpy(&hal, (unsigned char *)self + cm_stream_dispatch.field, sizeof(hal));
        struct cm_stream *stream = hal ? cm_stream_for(hal) : NULL;
        if (!result && stream) {
            atomic_fetch_add(&stream->standbys, 1);
            pthread_mutex_lock(&stream->lock); cm_reset_stream(stream, false);
            pthread_mutex_unlock(&stream->lock);
        }
    }
    return result;
}

static int cm_selftest(void)
{
    const float speeds[] = {.1f, 3.f, 100.f};
    const unsigned source_frames = 480000;
    float in[CM_BLOCK], out[CM_BLOCK];
    size_t text_size = 0;
    int failures = 0;
    cm_test_text[0] = 0;
    cm_test_failures = -1;
    for (unsigned test = 0; test < sizeof(speeds) / sizeof(*speeds); test++) {
        void *sonic = cm_sonic.create(48000, 1);
        if (!sonic) return -ENOMEM;
        cm_sonic.speed(sonic, speeds[test]); cm_sonic.pitch(sonic, 1.f);
        cm_sonic.rate(sonic, 1.f); cm_sonic.quality(sonic, 1);
        unsigned produced = 0, crossings = 0;
        float previous = 0;
        bool good = true;
        for (unsigned input = 0; input <= source_frames;) {
            if (input < source_frames) {
                unsigned count = source_frames - input;
                if (count > CM_BLOCK) count = CM_BLOCK;
                for (unsigned i = 0; i < count; i++)
                    in[i] = .25f * sinf((float)(input + i) * (2.f * 3.14159265358979323846f / 48.f));
                good = !!cm_sonic.write(sonic, in, count);
                input += count;
            } else { good = !!cm_sonic.flush(sonic); input++; }
            if (!good) break;
            int count;
            while ((count = cm_sonic.read(sonic, out, CM_BLOCK)) > 0) {
                for (int i = 0; i < count; i++) {
                    if (previous <= 0 && out[i] > 0) crossings++;
                    previous = out[i];
                }
                produced += count;
            }
        }
        double expected = source_frames / speeds[test];
        double hz = produced ? crossings * 48000. / produced : 0;
        bool pass = good && fabs(produced - expected) <= expected * .1 + 16 &&
                    fabs(hz - 1000.) < 150.;
        failures += !pass;
        if (text_size < sizeof(cm_test_text))
            text_size += snprintf(cm_test_text + text_size, sizeof(cm_test_text) - text_size,
                "sonic_%.3gx=frames:%u/%.0f,pitch:%.1fHz,%s\n", speeds[test], produced,
                expected, hz, pass ? "PASS" : "FAIL");
        cm_sonic.destroy(sonic);
    }
    cm_test_failures = failures;
    return failures ? -EDOM : 0;
}

static int cm_format_status(char *text, size_t size)
{
    struct cm_audio_wire wire;
    int result = cm_wire(&wire);
    unsigned live = 0;
    for (unsigned i = 0; i < cm_patch_count; i++) live += cm_patches[i].live;
    int used = snprintf(text, size,
        "agent_pid=%d\nabi=aarch64\nimplementation=hal-vtable-sonic\n"
        "hooks_installed=%u\npatches_live=%u\nclasses=%u\nstreams=%u\n"
        "stream_field=%zu\nsink_field=%zu\nwrite_slot=%zu\nposition_slot=%zu\n"
        "stream_write=0x%lx\nsink_write=0x%lx\n"
        "render_slot=%zu\nflush_slot=%zu\nnode_open_errno=%d\nnode_get_errno=%d\n"
        "node_report_errno=%d\nrate=%" PRId64 "/%" PRIu64 "\naudio_enabled=%u\n"
        "observer_calls=%" PRIuFAST64 "\nwrite_calls=%" PRIuFAST64 "\n"
        "logical_frames=%" PRIuFAST64 "\nphysical_frames=%" PRIuFAST64 "\n"
        "errors=%" PRIuFAST64 "\nunsupported=%" PRIuFAST64 "\n"
        "selftest_failures=%d\n%s",
        getpid(), atomic_load(&cm_installed), live, atomic_load(&cm_class_count),
        atomic_load(&cm_stream_count),
        cm_stream_dispatch.field, cm_sink_dispatch.field, cm_stream_dispatch.slot,
        cm_position_dispatch.slot, (unsigned long)cm_stream_write, (unsigned long)cm_sink_write,
        cm_render_dispatch.slot, cm_flush_dispatch.slot,
        atomic_load(&cm_open_error), atomic_load(&cm_get_error), atomic_load(&cm_report_error),
        (int64_t)wire.numerator, (uint64_t)wire.denominator,
        !!(wire.flags & CM_AUDIO_ENABLED), atomic_load(&cm_observed), atomic_load(&cm_calls),
        atomic_load(&cm_logical), atomic_load(&cm_physical), atomic_load(&cm_errors),
        atomic_load(&cm_unsupported), cm_test_failures, cm_test_text);
    for (unsigned i = 0; i < cm_stream_count && used >= 0 && (size_t)used < size; i++) {
        const struct cm_stream *stream = cm_streams[i];
        int added = snprintf(text + used, size - (size_t)used,
            "stream%u=hal:0x%lx,sample_rate:%u,mask:0x%x,format:%u,frame_bytes:%u\n"
            "stream%u_calls=processed:%" PRIuFAST64 ",bypass:%" PRIuFAST64 "\n"
            "stream%u_frames=input:%" PRIuFAST64 ",output:%" PRIuFAST64
                ",bypass:%" PRIuFAST64 "\n"
            "stream%u_state=created:%" PRIuFAST64 ",resets:%" PRIuFAST64
                ",standby:%" PRIuFAST64 ",flush:%" PRIuFAST64 "\n"
            "stream%u_position=calls:%" PRIuFAST64 ",result:%d,raw:%" PRIuFAST64
                ",mapped:%" PRIuFAST64 "\n"
            "stream%u_stamp=raw:%" PRIuFAST64 ",mapped:%" PRIuFAST64 "\n",
            i, (unsigned long)cm_address(stream->hal), stream->properties.sample_rate,
            stream->properties.channel_mask, stream->properties.format, stream->frame_bytes,
            i, atomic_load(&stream->processed_calls), atomic_load(&stream->bypass_calls),
            i, atomic_load(&stream->processed_input), atomic_load(&stream->processed_output),
            atomic_load(&stream->bypass_frames), i, atomic_load(&stream->sonic_created),
            atomic_load(&stream->resets), atomic_load(&stream->standbys),
            atomic_load(&stream->flushes), i, atomic_load(&stream->positions),
            atomic_load(&stream->position_result), atomic_load(&stream->raw_position),
            atomic_load(&stream->mapped_position), i, atomic_load(&stream->raw_stamp),
            atomic_load(&stream->mapped_stamp));
        if (added < 0 || (size_t)added >= size - (size_t)used) break;
        used += added;
    }
    return result;
}

__attribute__((visibility("default")))
int madeinheaven_audio_probe(char *text, size_t size)
{
    int result = cm_resolve();
    int status = cm_format_status(text, size);
    return result ? result : status;
}

__attribute__((visibility("default")))
int madeinheaven_audio_status(char *text, size_t size)
{
    if (cm_fd >= 0) cm_report();
    return cm_format_status(text, size);
}

__attribute__((visibility("default")))
int madeinheaven_audio_install(char *text, size_t size)
{
    int result = cm_resolve();
    struct cm_audio_wire wire;
    if (!result) result = cm_wire(&wire);
    if (!result && !atomic_load(&cm_installed)) {
        pthread_mutex_lock(&cm_lock);
        result = cm_patch_symbol(cm_stream_table, cm_stream_table_size, cm_stream_write,
                                  (uintptr_t)cm_hook_stream);
        if (!result) result = cm_patch_symbol(cm_sink_table, cm_sink_table_size,
                                              cm_sink_write, (uintptr_t)cm_hook_sink);
        if (!result) result = cm_patch_symbol(cm_stream_table, cm_stream_table_size,
                                              cm_standby, (uintptr_t)cm_hook_standby);
        /* A prior stop restored HAL slots as well as observer slots. Reapply
         * their recorded originals when reinstalling the same resident DSO. */
        if (!result) {
            for (unsigned i = 0; i < cm_patch_count; i++) {
                struct cm_patch *patch = &cm_patches[i];
                if (patch->live) continue;
                result = cm_store_slot(patch->slot, patch->original, patch->replacement);
                if (result) break;
                patch->live = true;
            }
        }
        if (!result) atomic_store(&cm_installed, true);
        pthread_mutex_unlock(&cm_lock);
    }
    if (!result) result = cm_report();
    if (result) {
        atomic_store(&cm_installed, false);
        pthread_mutex_lock(&cm_lock);
        for (unsigned i = cm_patch_count; i; i--) {
            struct cm_patch *patch = &cm_patches[i - 1];
            if (patch->live && !cm_store_slot(patch->slot, patch->replacement, patch->original))
                patch->live = false;
        }
        pthread_mutex_unlock(&cm_lock);
        cm_report();
    }
    cm_format_status(text, size);
    return result;
}

__attribute__((visibility("default")))
int madeinheaven_audio_selftest(char *text, size_t size)
{
    int result = cm_sonic_load();
    if (!result) result = cm_selftest();
    snprintf(text, size, "selftest_failures=%d\n%s", cm_test_failures, cm_test_text);
    return result;
}

__attribute__((visibility("default")))
int madeinheaven_audio_stop(char *text, size_t size)
{
    int result = 0;
    atomic_store(&cm_installed, false);
    pthread_mutex_lock(&cm_lock);
    for (unsigned i = cm_patch_count; i; i--) {
        struct cm_patch *patch = &cm_patches[i - 1];
        if (!patch->live) continue;
        int status = cm_store_slot(patch->slot, patch->replacement, patch->original);
        if (status) result = status;
        else patch->live = false;
    }
    pthread_mutex_unlock(&cm_lock);
    cm_report();
    cm_format_status(text, size);
    /* The DSO and records stay mapped so in-flight calls can return safely. */
    return result;
}
