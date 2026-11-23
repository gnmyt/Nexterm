#include "rdp.h"
#include "log.h"

#include <freerdp/addin.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/rdpsnd.h>
#include <freerdp/codec/audio.h>

#include <stdlib.h>
#include <string.h>

#define SUBSYSTEM "nexterm"
#define REPORTED_LATENCY_MS 100

typedef struct {
    rdpsndDevicePlugin device;
    rdp_t* rdp;
    UINT32 rate;
    UINT16 channels;
} audio_device;

static BOOL usable(const AUDIO_FORMAT* format) {
    return format && format->wFormatTag == WAVE_FORMAT_PCM && format->wBitsPerSample == 16
        && (format->nChannels == 1 || format->nChannels == 2)
        && format->nSamplesPerSec >= 8000 && format->nSamplesPerSec <= 48000;
}

static BOOL audio_format_supported(rdpsndDevicePlugin* device, const AUDIO_FORMAT* format) {
    (void) device;
    return usable(format);
}

static BOOL audio_default_format(rdpsndDevicePlugin* device, const AUDIO_FORMAT* desired, AUDIO_FORMAT* format) {
    (void) device;
    *format = *desired;
    format->wFormatTag = WAVE_FORMAT_PCM;
    format->wBitsPerSample = 16;
    format->nChannels = 2;
    format->nSamplesPerSec = 48000;
    format->nBlockAlign = 4;
    format->nAvgBytesPerSec = 48000 * 4;
    format->cbSize = 0;
    return TRUE;
}

static BOOL audio_open(rdpsndDevicePlugin* device, const AUDIO_FORMAT* format, const UINT32 latency) {
    audio_device* audio = (audio_device*) device;
    (void) latency;
    if (!usable(format)) return FALSE;
    audio->rate = format->nSamplesPerSec;
    audio->channels = format->nChannels;
    LOG_DEBUG("[rdp] audio: %u Hz, %u channel(s)", audio->rate, audio->channels);
    return TRUE;
}

static UINT audio_play(rdpsndDevicePlugin* device, const BYTE* data, const size_t size) {
    audio_device* audio = (audio_device*) device;
    if (!audio->rate || !audio->channels) return 0;
    const size_t frames = size / (2u * audio->channels);
    if (frames) nx_emit_audio_pcm(audio->rdp->src, (const void*) data, frames, (int) audio->rate, audio->channels);
    return REPORTED_LATENCY_MS;
}

static UINT32 audio_get_volume(rdpsndDevicePlugin* device) {
    (void) device;
    return 0xFFFFFFFF;
}

static BOOL audio_set_volume(rdpsndDevicePlugin* device, const UINT32 value) {
    (void) device; (void) value;
    return TRUE;
}

static void audio_close(rdpsndDevicePlugin* device) {
    (void) device;
}

static void audio_free(rdpsndDevicePlugin* device) {
    free(device);
}

static UINT VCAPITYPE audio_entry(const PFREERDP_RDPSND_DEVICE_ENTRY_POINTS entry_points) {
    rdpContext* context = freerdp_rdpsnd_get_context(entry_points->rdpsnd);
    audio_device* audio = calloc(1, sizeof(*audio));
    if (!context || !audio) {
        free(audio);
        return CHANNEL_RC_NO_MEMORY;
    }
    audio->rdp = ((rdp_context*) context)->rdp;
    audio->device.FormatSupported = audio_format_supported;
    audio->device.DefaultFormat = audio_default_format;
    audio->device.Open = audio_open;
    audio->device.Play = audio_play;
    audio->device.GetVolume = audio_get_volume;
    audio->device.SetVolume = audio_set_volume;
    audio->device.Close = audio_close;
    audio->device.Free = audio_free;
    entry_points->pRegisterRdpsndDevice(entry_points->rdpsnd, &audio->device);
    return CHANNEL_RC_OK;
}

PVIRTUALCHANNELENTRY rdp_addin_provider(const LPCSTR name, const LPCSTR subsystem, const LPCSTR type, const DWORD flags) {
    if (name && subsystem && !strcmp(name, RDPSND_CHANNEL_NAME) && !strcmp(subsystem, SUBSYSTEM))
        return (PVIRTUALCHANNELENTRY) (void (*)(void)) audio_entry;
    if (name && type && !strcmp(name, "drive") && !strcmp(type, "DeviceServiceEntry"))
        return (PVIRTUALCHANNELENTRY) (void (*)(void)) rdp_drive_entry;
    return freerdp_channels_load_static_addin_entry(name, subsystem, type, flags);
}

BOOL rdp_audio_configure(rdpSettings* settings) {
    const char* args[] = { RDPSND_CHANNEL_NAME, "sys:" SUBSYSTEM };
    return freerdp_settings_set_bool(settings, FreeRDP_AudioPlayback, TRUE)
        && freerdp_client_add_static_channel(settings, 2, args)
        && freerdp_client_add_dynamic_channel(settings, 2, args);
}
