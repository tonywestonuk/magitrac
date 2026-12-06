// mic_spectrum.cpp — ES8388 mic capture + FFT + beat detect for CoreS3.
//
// Reads 16-bit stereo from the shared audio codec (AUDIO_CODEC_RATE_HZ), takes the LEFT
// channel only, runs an FFT, broadcasts the 5 per-band magnitudes + beat info on
// each FFT cycle via PPOSB (pixelpostSendAudio).  No heartbeat — when the
// mic isn't active no packets go out.  Posts not running a mic-reactive
// effect drop PPOSB silently.

#include "mic_spectrum.h"
#include "audio_codec.h"
#include "drawbar_organ.h"         // organMicInUse
#include <Arduino.h>
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp32s3_dsp.h"           // hardware-accelerated FFT (~2 ms / 1024 pts)
#include <pixelpost_proto.h>

extern void pixelpostSendAudio(const uint8_t* bands,
                               uint32_t beatSeq, uint8_t beatStrength);

#define SAMPLE_RATE      AUDIO_CODEC_RATE_HZ
#define SAMPLES_PER_READ 1024     // frames per read (4096 bytes of 16-bit stereo from the codec)

// vReal stays as the public-facing "FFT magnitudes" buffer for
// bandMagnitude(); vImag is gone (esp_dsp returns magnitudes directly).
// monoBuf is the time-domain float input the FFT consumes.
static float*       vReal     = nullptr;
static float*       monoBuf   = nullptr;
static int16_t*     stereoBuf = nullptr;
static ESP32S3_FFT  fft;
static bool         fftInited = false;

static SemaphoreHandle_t sActiveSem   = nullptr;
static volatile bool     sBandsActive = false;   // pixelpost SoundSpectrum gate
static volatile bool     sChordActive = false;   // chord recogniser screen gate
static volatile bool     sScopeActive = false;   // oscilloscope screen gate
static bool              sBuffersUp   = false;
static volatile bool     sRecActive   = false;   // ADD SAMPLE recorder gate
static volatile bool     sMonActive   = false;   // ADD SAMPLE level monitor gate
static volatile int32_t  sMonPeak     = 0;
static inline bool wantActive() {
    return sBandsActive || sChordActive || sScopeActive || sRecActive || sMonActive;
}

// ── Recorder ──────────────────────────────────────────────────────────────
// The take goes into the caller's PSRAM buffer.  sRecInBlock brackets the
// task's copy so micRecStop() can wait it out before the buffer is touched.
static int16_t*          sRecBuf     = nullptr;
static uint32_t          sRecMax     = 0;
static volatile uint32_t sRecFrames  = 0;
static volatile int32_t  sRecPeak    = 0;
static volatile bool     sRecClip    = false;
static volatile bool     sRecInBlock = false;
static int               sRecSkip    = 0;       // reads still to drop at the start
static bool              sRecDcInit  = false;
static float             sRecX1 = 0.0f, sRecY1 = 0.0f;   // DC blocker state

static void processRecord() {
    if (sRecSkip > 0) { sRecSkip--; return; }
    uint32_t n = sRecFrames;
    int32_t  pk = sRecPeak;
    bool     clip = false;
    if (!sRecDcInit) { sRecX1 = (float)stereoBuf[0]; sRecY1 = 0.0f; sRecDcInit = true; }
    for (int i = 0; i < SAMPLES_PER_READ && n < sRecMax; i++) {
        int32_t raw = stereoBuf[i * 2 + 0];
        if (raw >= 32760 || raw <= -32760) clip = true;
        // One-pole DC blocker (~25 Hz): a mic offset left in would click at
        // the start and end of every note the sample plays.
        float x = (float)raw;
        float y = x - sRecX1 + 0.995f * sRecY1;
        sRecX1 = x; sRecY1 = y;
        int32_t s = (int32_t)lrintf(y);
        if (s >  32767) s =  32767;
        if (s < -32768) s = -32768;
        sRecBuf[n++] = (int16_t)s;
        int32_t a = s < 0 ? -s : s;
        if (a > pk) pk = a;
    }
    sRecPeak   = pk;
    if (clip) sRecClip = true;
    sRecFrames = n;
    if (n >= sRecMax) sRecActive = false;   // full: the take ends itself
}

bool micRecStart(int16_t* buf, uint32_t maxFrames) {
    if (!buf || !maxFrames || !sActiveSem) return false;
    micRecStop();
    sRecBuf    = buf;
    sRecMax    = maxFrames;
    sRecFrames = 0;
    sRecPeak   = 0;
    sRecClip   = false;
    sRecSkip   = sMonActive ? 0 : 2;   // monitoring: the reads are already current
    sRecDcInit = false;
    __sync_synchronize();
    sRecActive = true;
    xSemaphoreGive(sActiveSem);
    return true;
}

void micRecStop() {
    sRecActive = false;
    __sync_synchronize();
    for (int i = 0; i < 200 && sRecInBlock; i++) vTaskDelay(1);
}

bool     micRecRunning() { return sRecActive; }

void micMonitor(bool on) {
    if (!sActiveSem || on == sMonActive) return;
    sMonPeak   = 0;
    sMonActive = on;
    if (on) xSemaphoreGive(sActiveSem);
}

int32_t micMonitorPeak() {
    int32_t p = sMonPeak;
    sMonPeak = 0;
    return p;
}
uint32_t micRecFrames()  { return sRecFrames; }
bool     micRecClipped() { return sRecClip; }
int32_t  micRecPeakTake() {
    int32_t p = sRecPeak;
    sRecPeak = 0;
    return p;
}

static float gain[PP_AUDIO_BANDS_ALL];   // per-band AGC; seeded to 60 in spectrumInit()

// ── Chord path ────────────────────────────────────────────────────────────
// A second, larger FFT (4096-pt ≈ 7.8 Hz/bin at 32 kHz, 10.8 at 44.1) over a sliding window
// of the last four mic reads.  The 1024-pt band FFT is too coarse to separate
// semitones in the low/mid range; this one resolves them well enough to fold
// into a chroma vector.  Allocated only while the chord screen is up.
#define CHORD_FFT_SIZE 4096
static float*       chordWin   = nullptr;     // last CHORD_FFT_SIZE mono samples
static float*       chordMag   = nullptr;     // magnitudes out of chordFft
static int          chordFill  = 0;           // real samples held in chordWin
static ESP32S3_FFT  chordFft;
static bool         chordFftInited = false;
static bool         chordBuffersUp = false;

static portMUX_TYPE      chordMux  = portMUX_INITIALIZER_UNLOCKED;
static ChordResult       chordLatest;
static volatile uint32_t chordSeq  = 0;

// ── Oscilloscope path ─────────────────────────────────────────────────────
// One DC-blocked, column-averaged sample per display column.  No malloc'd
// buffers — the trace lives in this static array, copied to the UI under a
// spinlock.  (sScopeActive is declared with the other activity flags above.)
// Reads the LEFT channel (LINPUT1, the new mic) — the same source as
// chord + bands.
static int16_t           scopeTrace[SCOPE_COLS];
static portMUX_TYPE      scopeMux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t scopeSeq = 0;

static int freqToBin(float f) {
    float binHz = (float)SAMPLE_RATE / (float)SAMPLES_PER_READ;
    int bin = (int)lroundf(f / binHz);
    if (bin < 0) bin = 0;
    if (bin > SAMPLES_PER_READ / 2) bin = SAMPLES_PER_READ / 2;
    return bin;
}

static float bandMagnitude(float fLow, float fHigh) {
    int k0 = freqToBin(fLow);
    int k1 = freqToBin(fHigh);
    if (k1 < k0) { int t = k0; k0 = k1; k1 = t; }
    float sum = 0.0f;
    for (int k = k0; k <= k1; ++k) sum += vReal[k];
    return sum / (float)(k1 - k0 + 1);
}

static void freeBuffers() {
    // ESP32S3_FFT owns its PSRAM buffers via end()/destructor; we just
    // surrender the caller-side I/O buffers.  Don't call fft.end() here
    // because the next allocBuffers() can reuse the same FFT instance —
    // init() frees and reallocates the internals if the size changes.
    free(vReal);       vReal     = nullptr;
    free(monoBuf);     monoBuf   = nullptr;
    free(stereoBuf);   stereoBuf = nullptr;
    sBuffersUp = false;
}

static bool allocBuffers() {
    if (sBuffersUp) return true;
    // PSRAM: these stay up for as long as an audio-reactive light effect is
    // selected (after STOP too), and 12 KB of internal RAM is what the AI
    // request's TLS was then short of.  The codec read is a CPU copy.
    vReal     = (float*)  heap_caps_malloc(SAMPLES_PER_READ * sizeof(float), MALLOC_CAP_SPIRAM);
    monoBuf   = (float*)  heap_caps_malloc(SAMPLES_PER_READ * sizeof(float), MALLOC_CAP_SPIRAM);
    stereoBuf = (int16_t*)heap_caps_malloc(SAMPLES_PER_READ * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!vReal || !monoBuf || !stereoBuf) {
        Serial.println("[MIC] buffer alloc FAILED");
        freeBuffers();
        return false;
    }
    if (!fftInited) {
        if (!fft.init(SAMPLES_PER_READ, SAMPLES_PER_READ, SPECTRAL_AVERAGE)) {
            Serial.println("[MIC] fft.init FAILED — PSRAM exhausted?");
            freeBuffers();
            return false;
        }
        fftInited = true;
    }
    sBuffersUp = true;
    Serial.println("[MIC] buffers ready (hw FFT)");
    return true;
}

static void freeChord() {
    // Surrender the I/O buffers; keep chordFft's PSRAM internals once inited
    // (same policy as the band FFT — cheap to hold, avoids re-init churn).
    free(chordWin);  chordWin = nullptr;
    free(chordMag);  chordMag = nullptr;
    chordFill = 0;
    chordBuffersUp = false;
}

static bool allocChord() {
    if (chordBuffersUp) return true;
    // PSRAM — these are 16 KB each and only sequentially accessed; keep them
    // out of internal SRAM (shared with WiFi/pixelpost).  The chordFft owns
    // its own PSRAM working buffers (see esp32s3_dsp init).
    chordWin = (float*)ps_malloc(CHORD_FFT_SIZE * sizeof(float));
    chordMag = (float*)ps_malloc(CHORD_FFT_SIZE * sizeof(float));
    if (!chordWin || !chordMag) {
        Serial.println("[MIC] chord buffer alloc FAILED");
        freeChord();
        return false;
    }
    if (!chordFftInited) {
        if (!chordFft.init(CHORD_FFT_SIZE, CHORD_FFT_SIZE, SPECTRAL_AVERAGE)) {
            Serial.println("[MIC] chord fft.init FAILED — PSRAM exhausted?");
            freeChord();
            return false;
        }
        chordFftInited = true;
    }
    memset(chordWin, 0, CHORD_FFT_SIZE * sizeof(float));
    chordFill = 0;
    chordBuffersUp = true;
    Serial.println("[MIC] chord buffers ready (4096-pt FFT)");
    return true;
}

// Pixelpost band magnitudes + beat detect, broadcast each FFT cycle.  Reads
// the freshly captured monoBuf and runs the 1024-pt band FFT.
static void processBands() {
    // Hardware FFT — ~2 ms vs ~15 ms for arduinoFFT.  Output is real
    // magnitudes (first SAMPLES_PER_READ/2 bins are unique; we only
    // read the bass + octave bands below).  Hann window is applied
    // inside compute() — bandMagnitude downstream is unchanged.
    fft.compute(monoBuf, vReal, /*use_hann_window=*/true);

    // ── Beat detection (Patin-style energy threshold on bass band) ───
    // ~1 s of FFT frames (32 at 32 kHz) at whatever rate the codec runs.
    static const int BEAT_HIST = audioAt32k(32);
    static float    sBeatHistory[BEAT_HIST] = {0};
    static int      sBeatHistIdx  = 0;
    static bool     sBeatHistFull = false;
    static uint32_t sLastBeatMs   = 0;
    static uint32_t sBeatSeq      = 0;
    static uint8_t  sBeatStrength = 0;

    float bassMag = bandMagnitude(50.0f, 200.0f);

    int histN = sBeatHistFull ? BEAT_HIST : sBeatHistIdx;
    float histSum = 0.0f;
    for (int i = 0; i < histN; i++) histSum += sBeatHistory[i];
    float histMean = histN > 0 ? histSum / (float)histN : 0.0f;

    uint32_t nowMs = millis();
    const float    BEAT_THRESHOLD = 1.4f;
    const uint32_t BEAT_REFRACTORY_MS = 200;
    const float    BEAT_SQUELCH = 0.0008f;

    if (histMean > BEAT_SQUELCH &&
        bassMag > histMean * BEAT_THRESHOLD &&
        nowMs - sLastBeatMs > BEAT_REFRACTORY_MS) {
        sLastBeatMs = nowMs;
        int strength = (int)((bassMag / histMean - 1.0f) * 128.0f);
        if (strength < 32)  strength = 32;
        if (strength > 255) strength = 255;
        sBeatStrength = (uint8_t)strength;
        sBeatSeq++;
    }

    sBeatHistory[sBeatHistIdx] = bassMag;
    sBeatHistIdx = (sBeatHistIdx + 1) % BEAT_HIST;
    if (sBeatHistIdx == 0) sBeatHistFull = true;

    uint8_t bands[PP_AUDIO_BANDS_ALL] = {0};
    // Bands 0-3 walk an octave each from 65 Hz; band 4 absorbs everything
    // above 1040 Hz up to ~4160 Hz so cymbals/hats still register; band 5
    // (the 6th post's) is the octave above that.  This isn't a metering
    // analyser — it's lighting that *follows* the music.
    static const float EDGES[PP_AUDIO_BANDS_ALL + 1] = { 65, 130, 260, 520, 1040, 4160, 8320 };
    for (int i = 0; i < (int)PP_AUDIO_BANDS_ALL; i++) {
        float lowFreq  = EDGES[i];
        float highFreq = EDGES[i + 1];
        int itm = (int)(bandMagnitude(lowFreq, highFreq) * gain[i]);
        if (itm > 255) itm = 255;
        gain[i] *= (itm < 22) ? 1.01f : 0.97f;
        if (gain[i] < 1.0f)    gain[i] = 1.0f;
        if (gain[i] > 500.0f)  gain[i] = 500.0f;
        bands[i] = (uint8_t)itm;
    }

    pixelpostSendAudio(bands, sBeatSeq, sBeatStrength);
}

// Chroma + chord match over the sliding 4096-sample window.  Called per FFT
// cycle while the chord screen is up; analyses once the window has filled.
static void processChord() {
    // Slide the window: drop the oldest read, append the newest.  Reads the
    // LEFT channel (LINPUT1, the new mic) — the same source the pixelpost
    // bands and the scope use.  This is monoBuf (LEFT only, scaled to ±1).
    memmove(chordWin, chordWin + SAMPLES_PER_READ,
            (CHORD_FFT_SIZE - SAMPLES_PER_READ) * sizeof(float));
    float* dst = chordWin + (CHORD_FFT_SIZE - SAMPLES_PER_READ);
    for (int i = 0; i < SAMPLES_PER_READ; ++i)
        dst[i] = monoBuf[i];                               // LEFT channel
    if (chordFill < CHORD_FFT_SIZE) chordFill += SAMPLES_PER_READ;
    if (chordFill < CHORD_FFT_SIZE) return;        // not full yet — skip

    chordFft.compute(chordWin, chordMag, /*use_hann_window=*/true);
    ChordResult r = chordAnalyze(chordMag, CHORD_FFT_SIZE / 2,
                                 (float)SAMPLE_RATE, CHORD_FFT_SIZE);

    // Temporal debounce: the displayed chord only *changes* once a new reading
    // has repeated CHORD_STABLE_N times in a row.  Random noise yields a
    // different chord (or none) every frame and never stabilises, so it can't
    // promote itself onto the screen; a held chord agrees with itself and does.
    // The live chroma still updates every frame (bars move) — only the
    // name/root/quality decision is debounced.
    static const int    CHORD_STABLE_N = 3;
    static int8_t       candRoot  = -1;
    static ChordQuality candQual  = CH_NONE;
    static bool         candValid = false;
    static int          candAgree = 0;
    static int8_t       pubRoot   = -1;
    static ChordQuality pubQual   = CH_NONE;
    static bool         pubValid  = false;

    bool same = (r.valid == candValid && r.root == candRoot && r.quality == candQual);
    if (same) { if (candAgree < CHORD_STABLE_N) candAgree++; }
    else      { candValid = r.valid; candRoot = r.root; candQual = r.quality; candAgree = 1; }
    if (candAgree >= CHORD_STABLE_N) { pubValid = candValid; pubRoot = candRoot; pubQual = candQual; }

    ChordResult out = r;                 // keep the live chroma + level
    out.valid   = pubValid;              // but show the debounced decision
    out.root    = pubValid ? pubRoot : -1;
    out.quality = pubQual;

    portENTER_CRITICAL(&chordMux);
    chordLatest = out;
    chordSeq++;
    portEXIT_CRITICAL(&chordMux);
}

// Reduce the freshly captured frame to one sample per display column for the
// oscilloscope: the mean of each column's raw mic (LEFT) samples (a mild
// low-pass that tames per-sample noise and dilutes single-sample glitches),
// with a slow running DC estimate subtracted so the trace stays centred on the
// zero line.  Computed into a local, then published under the spinlock.
static void processScope() {
    const int ch = 0;   // LEFT input (LINPUT1) — new mic
    // Frame DC → slow running estimate (avoids per-frame vertical wobble when
    // the signal isn't an integer number of cycles per frame).
    long sum = 0;
    for (int s = 0; s < SAMPLES_PER_READ; ++s) sum += stereoBuf[s * 2 + ch];
    float dcFrame = (float)sum / (float)SAMPLES_PER_READ;
    static float dcEst = 0.0f;
    dcEst += (dcFrame - dcEst) * 0.05f;

    int16_t tr[SCOPE_COLS];
    for (int c = 0; c < SCOPE_COLS; ++c) {
        int s0 = (int)((long)c       * SAMPLES_PER_READ / SCOPE_COLS);
        int s1 = (int)((long)(c + 1) * SAMPLES_PER_READ / SCOPE_COLS);
        if (s1 <= s0) s1 = s0 + 1;
        long csum = 0;
        for (int s = s0; s < s1; ++s) csum += stereoBuf[s * 2 + ch];
        float m = (float)csum / (float)(s1 - s0) - dcEst;
        if (m >  32767.0f) m =  32767.0f;
        if (m < -32768.0f) m = -32768.0f;
        tr[c] = (int16_t)m;
    }
    portENTER_CRITICAL(&scopeMux);
    memcpy(scopeTrace, tr, sizeof(scopeTrace));
    scopeSeq++;
    portEXIT_CRITICAL(&scopeMux);
}

static void spectrumTask(void*) {
    bool yielded = false;
    for (;;) {
        if (!wantActive()) {
            freeBuffers();
            freeChord();
            xSemaphoreTake(sActiveSem, portMAX_DELAY);
            if (!wantActive()) continue;
        }
        // Buffers are down on a fresh wake — or because a setter re-raised a
        // flag right after a failed alloc.  Either way, never capture into a
        // null buffer: on failure drop every consumer and go back to sleep.
        if (!sBuffersUp && !allocBuffers()) {
            sBandsActive = false; sChordActive = false; sScopeActive = false;
            sRecActive = false; sMonActive = false;
            continue;
        }

        // Chord buffers come and go with the chord screen, independent of the
        // pixelpost bands.
        if (sChordActive && !chordBuffersUp) {
            if (!allocChord()) sChordActive = false;
        } else if (!sChordActive && chordBuffersUp) {
            freeChord();
        }

        // The vocoder has the mic: reading too would split the stream between
        // us and leave it grainy fragments.  The light bands hold meanwhile.
        if (organMicInUse()) {
            if (!yielded) { Serial.println("[MIC] standing aside for the vocoder"); yielded = true; }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (yielded) { Serial.println("[MIC] vocoder done, mic back"); yielded = false; }

        if (!audioCodecRecord((uint8_t*)stereoBuf, SAMPLES_PER_READ * 2 * sizeof(int16_t))) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        // L-only into mono, scaled into [-1, +1] for the FFT.  Switched from R
        // to L for the new mic (2026-06-25) — the capsule now drives the LEFT
        // input pair (LINPUT1).  Mixing in the unused R only adds its ADC noise
        // floor, so we take L alone.
        for (int i = 0; i < SAMPLES_PER_READ; i++) {
            monoBuf[i] = (float)stereoBuf[i * 2 + 0] / 32768.0f;
        }

        if (sBandsActive)                    processBands();
        if (sChordActive && chordBuffersUp)  processChord();
        if (sScopeActive)                    processScope();
        if (sMonActive) {
            int32_t pk = sMonPeak;
            for (int i = 0; i < SAMPLES_PER_READ; i++) {
                int32_t a = stereoBuf[i * 2 + 0];
                if (a < 0) a = -a;
                if (a > pk) pk = a;
            }
            sMonPeak = pk;
        }

        sRecInBlock = true;
        __sync_synchronize();
        if (sRecActive) processRecord();
        sRecInBlock = false;
    }
}

void spectrumInit() {
    if (sActiveSem) return;
    for (int i = 0; i < (int)PP_AUDIO_BANDS_ALL; i++) gain[i] = 60.0f;
    // The ESP-DSP FFT twiddle table is GLOBAL and shared by every ESP32S3_FFT
    // instance; dsps_fft2r_init_fc32() sizes it on the first call and ignores
    // later ones.  We now run two sizes (1024 band + 4096 chord), so size the
    // table for the largest here, before either instance's init() runs —
    // otherwise a band-first init would leave the table too small for the
    // 4096-pt chord FFT (garbage output / OOB reads).
    dsps_fft2r_init_fc32(NULL, CHORD_FFT_SIZE);
    sActiveSem = xSemaphoreCreateBinary();
    // Priority 10 (was 1).  The old prio-1 task sat one notch above idle and
    // was preempted by everything on core 0; 10 keeps the capture loop
    // responsive without outranking WiFi (prio 23).  Note: the ~10 Hz monitor
    // click turned out to be WiFi RF coupling, NOT scheduling — priority alone
    // doesn't fix it (see the 11g/n + beacon-interval change in setup()).
    xTaskCreatePinnedToCore(spectrumTask, "mic", 8192, NULL, 10, NULL, 0);
}

// The three setters may run before spectrumInit() (pixelpostInit() registers
// its receive callback first), when sActiveSem is still null: just latch the
// flag — the task checks it before its first wait.
void spectrumSetActive(bool active) {
    if (active == sBandsActive) return;      // no-op calls arrive per packet / per row — stay silent
    Serial.printf("[MIC] setActive(%d)\n", (int)active);
    sBandsActive = active;
    if (active && sActiveSem) xSemaphoreGive(sActiveSem);
}

void chordSetActive(bool active) {
    if (active == sChordActive) return;      // no-op calls arrive per packet / per row — stay silent
    Serial.printf("[MIC] chordSetActive(%d)\n", (int)active);
    sChordActive = active;
    if (active && sActiveSem) xSemaphoreGive(sActiveSem);
}

uint32_t chordResultSeq() { return chordSeq; }

ChordResult chordGetResult() {
    ChordResult r;
    portENTER_CRITICAL(&chordMux);
    r = chordLatest;
    portEXIT_CRITICAL(&chordMux);
    return r;
}

void scopeSetActive(bool active) {
    if (active == sScopeActive) return;      // no-op calls arrive per packet / per row — stay silent
    Serial.printf("[MIC] scopeSetActive(%d)\n", (int)active);
    sScopeActive = active;
    if (active && sActiveSem) xSemaphoreGive(sActiveSem);
}

uint32_t scopeResultSeq() { return scopeSeq; }

void scopeGetTrace(int16_t* out, int cols) {
    if (cols > SCOPE_COLS) cols = SCOPE_COLS;
    portENTER_CRITICAL(&scopeMux);
    memcpy(out, scopeTrace, cols * sizeof(int16_t));
    portEXIT_CRITICAL(&scopeMux);
}
