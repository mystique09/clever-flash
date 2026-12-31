/*
 * CleverFlash v1.0.0 — POSIX 44.1 kHz Stereo PCM Audio Ring
 * (host/src/cf_audio_posix.c — macOS AudioToolbox / Linux ALSA)
 */

#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "cf_host.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <AudioToolbox/AudioToolbox.h>

#define CF_AUD_RING_BYTES (44100u * 4u) /* 1.0s stereo I16 ring */
#define CF_AUD_BUF_BYTES  (2048u * 4u)
#define CF_AUD_NUM_BUFS   4u

static struct {
  bool              ready;
  AudioQueueRef     q;
  AudioQueueBufferRef bufs[CF_AUD_NUM_BUFS];
  pthread_mutex_t   mtx;
  uint8_t           ring[CF_AUD_RING_BYTES];
  uint32_t          rpos;
  uint32_t          wpos;
  uint32_t          avail;
} g_aud;

static void aq_callback(void *user, AudioQueueRef q, AudioQueueBufferRef buf) {
  (void)user;
  uint32_t want = buf->mAudioDataBytesCapacity;
  uint8_t *dst = (uint8_t *)buf->mAudioData;
  pthread_mutex_lock(&g_aud.mtx);
  uint32_t take = g_aud.avail < want ? g_aud.avail : want;
  for (uint32_t i = 0u; i < take; i++) {
    dst[i] = g_aud.ring[g_aud.rpos];
    g_aud.rpos = (g_aud.rpos + 1u) % CF_AUD_RING_BYTES;
  }
  g_aud.avail -= take;
  pthread_mutex_unlock(&g_aud.mtx);
  if (take < want) memset(dst + take, 0, want - take);
  buf->mAudioDataByteSize = want;
  AudioQueueEnqueueBuffer(q, buf, 0, NULL);
}

bool cf_audio_init(void) {
  if (g_aud.ready) return true;
  memset(&g_aud, 0, sizeof(g_aud));
  pthread_mutex_init(&g_aud.mtx, NULL);
  AudioStreamBasicDescription fmt;
  memset(&fmt, 0, sizeof(fmt));
  fmt.mSampleRate = 44100.0;
  fmt.mFormatID = kAudioFormatLinearPCM;
  fmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
  fmt.mBitsPerChannel = 16;
  fmt.mChannelsPerFrame = 2;
  fmt.mBytesPerFrame = 4;
  fmt.mFramesPerPacket = 1;
  fmt.mBytesPerPacket = 4;
  if (AudioQueueNewOutput(&fmt, aq_callback, NULL, NULL, NULL, 0, &g_aud.q) != noErr) {
    pthread_mutex_destroy(&g_aud.mtx);
    return false;
  }
  for (uint32_t i = 0u; i < CF_AUD_NUM_BUFS; i++) {
    AudioQueueAllocateBuffer(g_aud.q, CF_AUD_BUF_BYTES, &g_aud.bufs[i]);
    memset(g_aud.bufs[i]->mAudioData, 0, CF_AUD_BUF_BYTES);
    g_aud.bufs[i]->mAudioDataByteSize = CF_AUD_BUF_BYTES;
    AudioQueueEnqueueBuffer(g_aud.q, g_aud.bufs[i], 0, NULL);
  }
  AudioQueueStart(g_aud.q, NULL);
  g_aud.ready = true;
  return true;
}

void cf_audio_submit_pcm(const uint8_t *pcm, size_t byte_len) {
  if (!g_aud.ready || !pcm || byte_len < 4u) return;
  pthread_mutex_lock(&g_aud.mtx);
  for (size_t i = 0u; i < byte_len; i++) {
    if (g_aud.avail >= CF_AUD_RING_BYTES) {
      g_aud.rpos = (g_aud.rpos + 1u) % CF_AUD_RING_BYTES;
      g_aud.avail--;
    }
    g_aud.ring[g_aud.wpos] = pcm[i];
    g_aud.wpos = (g_aud.wpos + 1u) % CF_AUD_RING_BYTES;
    g_aud.avail++;
  }
  pthread_mutex_unlock(&g_aud.mtx);
}

void cf_audio_reset(void) {
  if (!g_aud.ready) return;
  pthread_mutex_lock(&g_aud.mtx);
  g_aud.rpos = 0u; g_aud.wpos = 0u; g_aud.avail = 0u;
  pthread_mutex_unlock(&g_aud.mtx);
}

void cf_audio_shutdown(void) {
  if (!g_aud.ready) return;
  AudioQueueStop(g_aud.q, true);
  AudioQueueDispose(g_aud.q, true);
  pthread_mutex_destroy(&g_aud.mtx);
  g_aud.ready = false;
}

#elif defined(__linux__) && defined(CF_HAVE_ALSA)
#include <alsa/asoundlib.h>

static snd_pcm_t *g_alsa = NULL;

bool cf_audio_init(void) {
  if (g_alsa) return true;
  if (snd_pcm_open(&g_alsa, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) {
    g_alsa = NULL;
    return false;
  }
  if (snd_pcm_set_params(g_alsa, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                         2, 44100, 1, 60000) < 0) {
    snd_pcm_close(g_alsa);
    g_alsa = NULL;
    return false;
  }
  return true;
}

void cf_audio_submit_pcm(const uint8_t *pcm, size_t byte_len) {
  if (!g_alsa || !pcm || byte_len < 4u) return;
  snd_pcm_uframes_t frames = (snd_pcm_uframes_t)(byte_len / 4u);
  snd_pcm_sframes_t rc = snd_pcm_writei(g_alsa, pcm, frames);
  if (rc == -EPIPE) {
    snd_pcm_prepare(g_alsa);
    (void)snd_pcm_writei(g_alsa, pcm, frames);
  }
}

void cf_audio_reset(void) {
  if (g_alsa) { snd_pcm_drop(g_alsa); snd_pcm_prepare(g_alsa); }
}

void cf_audio_shutdown(void) {
  if (g_alsa) { snd_pcm_close(g_alsa); g_alsa = NULL; }
}

#else

bool cf_audio_init(void) { return false; }
void cf_audio_submit_pcm(const uint8_t *pcm, size_t byte_len) { (void)pcm; (void)byte_len; }
void cf_audio_reset(void) {}
void cf_audio_shutdown(void) {}

#endif
