/* The guest's sound on the host (Mac or iOS): playback through an output AudioUnit
   and microphone capture through an input AudioUnit (RemoteIO bus 1 on iOS, HALOutput
   on macOS). Both callbacks are lock-free against the virtio-snd rings; unit lifecycle
   and route-change reconfiguration serialize under audio_mu. */
#include "audio_mac.h"

#include <AudioToolbox/AudioToolbox.h>
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#include <CoreAudio/CoreAudio.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#if TARGET_OS_IPHONE
#define HV_OUTPUT_UNIT kAudioUnitSubType_RemoteIO
#define HV_INPUT_UNIT kAudioUnitSubType_RemoteIO
#else
#define HV_OUTPUT_UNIT kAudioUnitSubType_DefaultOutput
#define HV_INPUT_UNIT kAudioUnitSubType_HALOutput
#endif

static pthread_mutex_t audio_mu = PTHREAD_MUTEX_INITIALIZER;
static HvVirtioSnd *attached_snd;

static AudioComponentInstance unit;
static int unit_running;
static unsigned cur_channels, cur_format, cur_rate;

static AudioComponentInstance in_unit;
static int in_running;
static unsigned in_channels, in_format, in_rate, in_frame_bytes;
static uint8_t *cap_scratch;
static uint32_t cap_scratch_len;

static void fill_asbd(AudioStreamBasicDescription *f, unsigned channels, unsigned format, unsigned rate_hz) {
    unsigned bytes = format == HV_VSND_FMT_S16 ? 2 : 4;
    *f = (AudioStreamBasicDescription){0};
    f->mSampleRate = rate_hz;
    f->mFormatID = kAudioFormatLinearPCM;
    f->mFormatFlags = (format == HV_VSND_FMT_FLOAT ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger) |
                      kAudioFormatFlagIsPacked;
    f->mBytesPerPacket = f->mBytesPerFrame = bytes * channels;
    f->mFramesPerPacket = 1;
    f->mChannelsPerFrame = channels;
    f->mBitsPerChannel = bytes * 8;
}

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                       UInt32 frames, AudioBufferList *io) {
    (void)flags, (void)ts, (void)bus, (void)frames;
    HvVirtioSnd *d = ref;
    for (UInt32 i = 0; i < io->mNumberBuffers; i++)
        hv_virtio_snd_pull(d, io->mBuffers[i].mData, io->mBuffers[i].mDataByteSize);
    return noErr;
}

static OSStatus input_render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                             UInt32 frames, AudioBufferList *io) {
    (void)io;
    HvVirtioSnd *d = ref;
    uint32_t need = frames * in_frame_bytes;
    if (!in_unit || !cap_scratch || need == 0 || need > cap_scratch_len) return noErr;
    AudioBufferList abl;
    abl.mNumberBuffers = 1;
    abl.mBuffers[0].mNumberChannels = in_channels;
    abl.mBuffers[0].mDataByteSize = need;
    abl.mBuffers[0].mData = cap_scratch;
    if (AudioUnitRender(in_unit, flags, ts, bus, frames, &abl) == noErr)
        hv_virtio_snd_push(d, cap_scratch, abl.mBuffers[0].mDataByteSize);
    return noErr;
}

static void dispose_output_locked(void) {
    if (unit) {
        AudioOutputUnitStop(unit);
        AudioUnitUninitialize(unit);
        AudioComponentInstanceDispose(unit);
        unit = NULL;
    }
    unit_running = 0;
}

static void dispose_input_locked(void) {
    if (in_unit) {
        AudioOutputUnitStop(in_unit);
        AudioUnitUninitialize(in_unit);
        AudioComponentInstanceDispose(in_unit);
        in_unit = NULL;
    }
    in_running = 0;
}

static int start_output_locked(HvVirtioSnd *d, unsigned channels, unsigned format, unsigned rate_hz) {
    if (unit && (channels != cur_channels || format != cur_format || rate_hz != cur_rate)) dispose_output_locked();
    if (!unit) {
        AudioComponentDescription desc = {kAudioUnitType_Output, HV_OUTPUT_UNIT, kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent comp = AudioComponentFindNext(NULL, &desc);
        if (!comp || AudioComponentInstanceNew(comp, &unit) != noErr) return -1;
        AudioStreamBasicDescription f;
        fill_asbd(&f, channels, format, rate_hz);
        AURenderCallbackStruct cb = {render, d};
        if (AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f) != noErr ||
            AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb) != noErr ||
            AudioUnitInitialize(unit) != noErr) {
            fprintf(stderr, "hengevm: sound: the output device refused %u ch, format %u, %u Hz\n", channels, format, rate_hz);
            AudioComponentInstanceDispose(unit);
            unit = NULL;
            return -1;
        }
        cur_channels = channels, cur_format = format, cur_rate = rate_hz;
    }
    if (!unit_running && AudioOutputUnitStart(unit) == noErr) unit_running = 1;
    return unit_running ? 0 : -1;
}

static int start_input_locked(HvVirtioSnd *d, unsigned channels, unsigned format, unsigned rate_hz) {
    if (in_unit && (channels != in_channels || format != in_format || rate_hz != in_rate)) dispose_input_locked();
    if (!in_unit) {
        AudioComponentDescription desc = {kAudioUnitType_Output, HV_INPUT_UNIT, kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent comp = AudioComponentFindNext(NULL, &desc);
        if (!comp || AudioComponentInstanceNew(comp, &in_unit) != noErr) return -1;
        UInt32 one = 1, zero = 0;
        if (AudioUnitSetProperty(in_unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &one, sizeof one) != noErr ||
            AudioUnitSetProperty(in_unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &zero, sizeof zero) != noErr) {
            AudioComponentInstanceDispose(in_unit);
            in_unit = NULL;
            return -1;
        }
#if !TARGET_OS_IPHONE
        AudioDeviceID dev = kAudioObjectUnknown;
        UInt32 sz = sizeof dev;
        AudioObjectPropertyAddress addr = {kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal,
                                           kAudioObjectPropertyElementMain};
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &sz, &dev) != noErr ||
            dev == kAudioObjectUnknown ||
            AudioUnitSetProperty(in_unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof dev) !=
                noErr) {
            AudioComponentInstanceDispose(in_unit);
            in_unit = NULL;
            return -1;
        }
#endif
        AudioStreamBasicDescription f;
        fill_asbd(&f, channels, format, rate_hz);
        in_channels = channels;
        in_format = format;
        in_rate = rate_hz;
        in_frame_bytes = f.mBytesPerFrame;
        if (cap_scratch_len < 65536) {
            uint8_t *buf = realloc(cap_scratch, 65536);
            if (!buf) {
                AudioComponentInstanceDispose(in_unit);
                in_unit = NULL;
                return -1;
            }
            cap_scratch = buf;
            cap_scratch_len = 65536;
        }
        AURenderCallbackStruct cb = {input_render, d};
        if (AudioUnitSetProperty(in_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &f, sizeof f) != noErr ||
            AudioUnitSetProperty(in_unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, &cb, sizeof cb) !=
                noErr ||
            AudioUnitInitialize(in_unit) != noErr) {
            fprintf(stderr, "hengevm: sound: the input device refused %u ch, format %u, %u Hz\n", channels, format, rate_hz);
            AudioComponentInstanceDispose(in_unit);
            in_unit = NULL;
            return -1;
        }
    }
    if (!in_running && AudioOutputUnitStart(in_unit) == noErr) in_running = 1;
    return in_running ? 0 : -1;
}

static int start(void *opaque, unsigned channels, unsigned format, unsigned rate_hz) {
    pthread_mutex_lock(&audio_mu);
    int r = start_output_locked(opaque, channels, format, rate_hz);
    pthread_mutex_unlock(&audio_mu);
    return r;
}

static void stop(void *opaque) {
    (void)opaque;
    pthread_mutex_lock(&audio_mu);
    if (unit && unit_running) AudioOutputUnitStop(unit); /* waits for the render callback to finish */
    unit_running = 0;
    pthread_mutex_unlock(&audio_mu);
}

static int start_capture(void *opaque, unsigned channels, unsigned format, unsigned rate_hz) {
    pthread_mutex_lock(&audio_mu);
    int r = start_input_locked(opaque, channels, format, rate_hz);
    pthread_mutex_unlock(&audio_mu);
    return r;
}

static void stop_capture(void *opaque) {
    (void)opaque;
    pthread_mutex_lock(&audio_mu);
    if (in_unit && in_running) AudioOutputUnitStop(in_unit);
    in_running = 0;
    pthread_mutex_unlock(&audio_mu);
}

void hv_audio_attach(HvVirtioSnd *d) {
    pthread_mutex_lock(&audio_mu);
    attached_snd = d;
    d->backend = (HvVirtioSndBackend){start, stop, start_capture, stop_capture, d};
    pthread_mutex_unlock(&audio_mu);
}

void hv_audio_reconfigure(void) {
    pthread_mutex_lock(&audio_mu);
    HvVirtioSnd *d = attached_snd;
    int was_out = unit_running, was_in = in_running;
    unsigned oc = cur_channels, of = cur_format, orate = cur_rate;
    unsigned ic = in_channels, ifmt = in_format, irate = in_rate;
    dispose_output_locked();
    dispose_input_locked();
    if (d && was_out && oc && orate) start_output_locked(d, oc, of, orate);
    if (d && was_in && ic && irate) start_input_locked(d, ic, ifmt, irate);
    pthread_mutex_unlock(&audio_mu);
}

void hv_audio_detach(void) {
    pthread_mutex_lock(&audio_mu);
    attached_snd = NULL;
    dispose_output_locked();
    dispose_input_locked();
    free(cap_scratch);
    cap_scratch = NULL;
    cap_scratch_len = 0;
    cur_channels = cur_format = cur_rate = 0;
    in_channels = in_format = in_rate = in_frame_bytes = 0;
    pthread_mutex_unlock(&audio_mu);
}
