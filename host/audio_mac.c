/* The guest's sound on the host (Mac or iOS): the default output device through an AudioUnit
   whose render callback pulls PCM straight from the virtio-snd ring. The unit
   is set to the stream's own format, and CoreAudio converts to the device. */
#include "audio_mac.h"

#include <AudioToolbox/AudioToolbox.h>
#include <TargetConditionals.h>

/* The Mac's default output device, or the iOS app's own output (the app sets its audio session to playback). */
#if TARGET_OS_IPHONE
#define HV_OUTPUT_UNIT kAudioUnitSubType_RemoteIO
#else
#define HV_OUTPUT_UNIT kAudioUnitSubType_DefaultOutput
#endif
#include <stdio.h>
#include <string.h>

static AudioComponentInstance unit;
static int unit_running;
static unsigned cur_channels, cur_format, cur_rate;

/* Capture (iOS only): a second RemoteIO unit with its input bus enabled. Its
   callback renders mic frames out of the input bus and pushes them, as-is, into
   the device ring; the unit is configured to the capture stream's own format
   so no conversion is needed here. macOS has no mic path yet. */
#if TARGET_OS_IPHONE
static AudioComponentInstance mic_unit;
static int mic_running;
static unsigned mic_channels, mic_format, mic_rate;

static OSStatus mic_input(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                          UInt32 frames, AudioBufferList *io) {
    (void)flags, (void)bus;
    HvVirtioSnd *d = ref;
    /* render the mic frames into the buffers the unit handed us, then push */
    if (AudioUnitRender(mic_unit, 0, ts, 0, frames, io) != noErr) return noErr;
    if (io->mNumberBuffers == 1) {
        hv_virtio_snd_capture_push(d, io->mBuffers[0].mData, io->mBuffers[0].mDataByteSize);
    } else {
        /* one buffer per channel: weave them back into frames on a scratch */
        unsigned sample = mic_format == HV_VSND_FMT_S16 ? 2 : 4;
        static __thread uint8_t scratch[1 << 16];
        UInt32 bytes = frames * sample * io->mNumberBuffers;
        if (bytes <= sizeof scratch) {
            for (UInt32 i = 0; i < frames; i++)
                for (UInt32 b = 0; b < io->mNumberBuffers; b++)
                    memcpy(scratch + (i * io->mNumberBuffers + b) * sample,
                           (uint8_t *)io->mBuffers[b].mData + i * sample, sample);
            hv_virtio_snd_capture_push(d, scratch, bytes);
        }
    }
    return noErr;
}

static int capture_start(void *opaque, unsigned channels, unsigned format, unsigned rate_hz) {
    HvVirtioSnd *d = opaque;
    if (mic_unit && (channels != mic_channels || format != mic_format || rate_hz != mic_rate)) {
        AudioOutputUnitStop(mic_unit);
        AudioUnitUninitialize(mic_unit);
        AudioComponentInstanceDispose(mic_unit);
        mic_unit = NULL;
        mic_running = 0;
    }
    if (!mic_unit) {
        AudioComponentDescription desc = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO,
                                          kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent comp = AudioComponentFindNext(NULL, &desc);
        if (!comp || AudioComponentInstanceNew(comp, &mic_unit) != noErr) return -1;
        unsigned bytes = format == HV_VSND_FMT_S16 ? 2 : 4;
        AudioStreamBasicDescription f = {0};
        f.mSampleRate = rate_hz;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = (format == HV_VSND_FMT_FLOAT ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger) |
                         kAudioFormatFlagIsPacked;
        f.mBytesPerPacket = f.mBytesPerFrame = bytes * channels;
        f.mFramesPerPacket = 1;
        f.mChannelsPerFrame = channels;
        f.mBitsPerChannel = bytes * 8;
        UInt32 enable = 1, disable = 0;
        AURenderCallbackStruct cb = {mic_input, d};
        /* Input bus format lives on the output scope of bus 1 on RemoteIO;
           set the input scope too, and only refuse when neither took. */
        OSStatus out_fmt = AudioUnitSetProperty(mic_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &f, sizeof f);
        OSStatus in_fmt = AudioUnitSetProperty(mic_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 1, &f, sizeof f);
        if ((out_fmt != noErr && in_fmt != noErr) ||
            AudioUnitSetProperty(mic_unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &enable, sizeof enable) != noErr ||
            AudioUnitSetProperty(mic_unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 0, &disable, sizeof disable) != noErr ||
            AudioUnitSetProperty(mic_unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Input, 1, &cb, sizeof cb) != noErr ||
            AudioUnitSetProperty(mic_unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0,
                                 &(UInt32){4096}, sizeof(UInt32)) != noErr ||
            AudioUnitInitialize(mic_unit) != noErr) {
            fprintf(stderr, "hengevm: sound: the microphone refused %u ch, format %u, %u Hz\n", channels, format, rate_hz);
            AudioComponentInstanceDispose(mic_unit);
            mic_unit = NULL;
            return -1;
        }
        mic_channels = channels, mic_format = format, mic_rate = rate_hz;
    }
    if (!mic_running && AudioOutputUnitStart(mic_unit) == noErr) mic_running = 1;
    return mic_running ? 0 : -1;
}

static void capture_stop(void *opaque) {
    (void)opaque;
    if (mic_unit && mic_running) AudioOutputUnitStop(mic_unit); /* waits for the input callback to finish */
    mic_running = 0;
}
#else
static int capture_start(void *opaque, unsigned channels, unsigned format, unsigned rate_hz) {
    (void)opaque, (void)channels, (void)format, (void)rate_hz;
    return -1; /* no mic path on the Mac host yet; the guest stream runs on silence */
}

static void capture_stop(void *opaque) {
    (void)opaque;
}
#endif

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                       UInt32 frames, AudioBufferList *io) {
    (void)flags, (void)ts, (void)bus, (void)frames;
    HvVirtioSnd *d = ref;
    for (UInt32 i = 0; i < io->mNumberBuffers; i++)
        hv_virtio_snd_pull(d, io->mBuffers[i].mData, io->mBuffers[i].mDataByteSize);
    return noErr;
}

static int start(void *opaque, unsigned channels, unsigned format, unsigned rate_hz) {
    HvVirtioSnd *d = opaque;
    if (unit && (channels != cur_channels || format != cur_format || rate_hz != cur_rate)) {
        AudioOutputUnitStop(unit);
        AudioUnitUninitialize(unit);
        AudioComponentInstanceDispose(unit);
        unit = NULL;
        unit_running = 0;
    }
    if (!unit) {
        AudioComponentDescription desc = {kAudioUnitType_Output, HV_OUTPUT_UNIT,
                                          kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent comp = AudioComponentFindNext(NULL, &desc);
        if (!comp || AudioComponentInstanceNew(comp, &unit) != noErr) return -1;
        unsigned bytes = format == HV_VSND_FMT_S16 ? 2 : 4;
        AudioStreamBasicDescription f = {0};
        f.mSampleRate = rate_hz;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = (format == HV_VSND_FMT_FLOAT ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger) |
                         kAudioFormatFlagIsPacked;
        f.mBytesPerPacket = f.mBytesPerFrame = bytes * channels;
        f.mFramesPerPacket = 1;
        f.mChannelsPerFrame = channels;
        f.mBitsPerChannel = bytes * 8;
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

static void stop(void *opaque) {
    (void)opaque;
    if (unit && unit_running) AudioOutputUnitStop(unit); /* waits for the render callback to finish */
    unit_running = 0;
}

void hv_audio_attach(HvVirtioSnd *d) {
    d->backend = (HvVirtioSndBackend){start, stop, capture_start, capture_stop, d};
}

void hv_audio_detach(void) {
    if (unit) {
        AudioOutputUnitStop(unit);
        AudioUnitUninitialize(unit);
        AudioComponentInstanceDispose(unit);
        unit = NULL;
    }
    unit_running = 0;
    cur_channels = cur_format = cur_rate = 0;
#if TARGET_OS_IPHONE
    if (mic_unit) {
        AudioOutputUnitStop(mic_unit);
        AudioUnitUninitialize(mic_unit);
        AudioComponentInstanceDispose(mic_unit);
        mic_unit = NULL;
    }
    mic_running = 0;
    mic_channels = mic_format = mic_rate = 0;
#endif
}
