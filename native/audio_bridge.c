#include <jni.h>
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>

typedef int32_t aaudio_result_t;
typedef int32_t aaudio_direction_t;
typedef int32_t aaudio_format_t;
typedef void    AAudioStreamBuilder;
typedef void    AAudioStream;

#define AAUDIO_OK               0
#define AAUDIO_DIRECTION_INPUT  1
#define AAUDIO_FORMAT_PCM_I16   1
/* Tuned for VoIP: platform applies AEC + AGC + NS where the device supports it */
#define AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION 7

typedef aaudio_result_t (*fp_createBuilder)(AAudioStreamBuilder**);
typedef void            (*fp_setDirection)(AAudioStreamBuilder*, aaudio_direction_t);
typedef void            (*fp_setSampleRate)(AAudioStreamBuilder*, int32_t);
typedef void            (*fp_setChannelCount)(AAudioStreamBuilder*, int32_t);
typedef void            (*fp_setFormat)(AAudioStreamBuilder*, aaudio_format_t);
typedef void            (*fp_setBufferCapacity)(AAudioStreamBuilder*, int32_t);
typedef void            (*fp_setInputPreset)(AAudioStreamBuilder*, int32_t);
typedef aaudio_result_t (*fp_openStream)(AAudioStreamBuilder*, AAudioStream**);
typedef aaudio_result_t (*fp_deleteBuilder)(AAudioStreamBuilder*);
typedef aaudio_result_t (*fp_requestStart)(AAudioStream*);
typedef aaudio_result_t (*fp_requestStop)(AAudioStream*);
typedef aaudio_result_t (*fp_closeStream)(AAudioStream*);
typedef aaudio_result_t (*fp_read)(AAudioStream*, void*, int32_t, int64_t);

static void*         g_alib  = NULL;
#define MAX_INPUT_STREAMS 8
typedef struct {
    AAudioStream*   s;        /* NULL = slot free */
    pthread_mutex_t m;        /* serialises read / start / stop / close on this stream */
    int             running;
} InStream;
static InStream        g_in[MAX_INPUT_STREAMS];
static int             g_in_init = 0;
static pthread_mutex_t g_in_lock = PTHREAD_MUTEX_INITIALIZER;

static fp_createBuilder     fn_createBuilder;
static fp_setDirection      fn_setDirection;
static fp_setSampleRate     fn_setSampleRate;
static fp_setChannelCount   fn_setChannelCount;
static fp_setFormat         fn_setFormat;
static fp_setBufferCapacity fn_setBufferCapacity;
static fp_setInputPreset    fn_setInputPreset;   /* API 28+, may be NULL */
static fp_openStream        fn_openStream;
static fp_deleteBuilder     fn_deleteBuilder;
static fp_requestStart      fn_requestStart;
static fp_requestStop       fn_requestStop;
static fp_closeStream       fn_closeStream;
static fp_read              fn_read;

static int load_aaudio() {
    if (g_alib) return 1;
    g_alib = dlopen("libaaudio.so", RTLD_NOW);
    if (!g_alib) return 0;
    fn_createBuilder     = dlsym(g_alib, "AAudio_createStreamBuilder");
    fn_setDirection      = dlsym(g_alib, "AAudioStreamBuilder_setDirection");
    fn_setSampleRate     = dlsym(g_alib, "AAudioStreamBuilder_setSampleRate");
    fn_setChannelCount   = dlsym(g_alib, "AAudioStreamBuilder_setChannelCount");
    fn_setFormat         = dlsym(g_alib, "AAudioStreamBuilder_setFormat");
    fn_setBufferCapacity = dlsym(g_alib, "AAudioStreamBuilder_setBufferCapacityInFrames");
    fn_setInputPreset    = dlsym(g_alib, "AAudioStreamBuilder_setInputPreset");
    fn_openStream        = dlsym(g_alib, "AAudioStreamBuilder_openStream");
    fn_deleteBuilder     = dlsym(g_alib, "AAudioStreamBuilder_delete");
    fn_requestStart      = dlsym(g_alib, "AAudioStream_requestStart");
    fn_requestStop       = dlsym(g_alib, "AAudioStream_requestStop");
    fn_closeStream       = dlsym(g_alib, "AAudioStream_close");
    fn_read              = dlsym(g_alib, "AAudioStream_read");
    return fn_createBuilder != NULL && fn_read != NULL;
}

static aaudio_result_t open_input(int rate, int frames, int voice_comm, AAudioStream** out) {
    AAudioStreamBuilder* b = NULL;
    if (fn_createBuilder(&b) != AAUDIO_OK || !b) return -101;
    fn_setDirection(b, AAUDIO_DIRECTION_INPUT);
    fn_setSampleRate(b, rate);
    fn_setChannelCount(b, 1);
    fn_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    if (frames > 0) fn_setBufferCapacity(b, frames);
    if (voice_comm && fn_setInputPreset)
        fn_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
    aaudio_result_t r = fn_openStream(b, out);
    fn_deleteBuilder(b);
    return r;
}

static InStream* get_in(jint h) {
    if (h < 0 || h >= MAX_INPUT_STREAMS) return NULL;
    return &g_in[h];
}

/* Returns a handle >= 0 on success, or a negative AAudio error code.
 * Every TargetDataLine gets its own stream. */
JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudio_open(JNIEnv* e, jclass c, jint rate, jint frames) {
    if (!load_aaudio()) return -100;
    pthread_mutex_lock(&g_in_lock);
    if (!g_in_init) {
        for (int i = 0; i < MAX_INPUT_STREAMS; i++) pthread_mutex_init(&g_in[i].m, NULL);
        g_in_init = 1;
    }
    int slot = -1;
    for (int i = 0; i < MAX_INPUT_STREAMS; i++)
        if (!g_in[i].s) { slot = i; break; }
    if (slot < 0) { pthread_mutex_unlock(&g_in_lock); return -102; }

    AAudioStream* s = NULL;
    /* Try echo-cancelling preset first; fall back to the default preset if the device rejects it. */
    aaudio_result_t r = open_input(rate, frames, 1, &s);
    if (r != AAUDIO_OK) { s = NULL; r = open_input(rate, frames, 0, &s); }
    if (r != AAUDIO_OK || !s) { pthread_mutex_unlock(&g_in_lock); return r != AAUDIO_OK ? (jint)r : -103; }
    pthread_mutex_lock(&g_in[slot].m);
    g_in[slot].s = s;
    g_in[slot].running = 0;
    pthread_mutex_unlock(&g_in[slot].m);
    pthread_mutex_unlock(&g_in_lock);
    return slot;
}

JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudio_start(JNIEnv* e, jclass c, jint h) {
    InStream* st = get_in(h);
    if (!st) return -1;
    pthread_mutex_lock(&st->m);
    jint r = -1;
    if (st->s) { r = (jint)fn_requestStart(st->s); st->running = 1; }
    pthread_mutex_unlock(&st->m);
    return r;
}

/* Waits for a read in flight (reads use short timeouts) so that stop never overlaps a read:
 * that overlap makes Android abort the process in ClientProxy::releaseBuffer. */
JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudio_stop(JNIEnv* e, jclass c, jint h) {
    InStream* st = get_in(h);
    if (!st) return -1;
    pthread_mutex_lock(&st->m);
    st->running = 0;
    jint r = -1;
    if (st->s) r = (jint)fn_requestStop(st->s);
    pthread_mutex_unlock(&st->m);
    return r;
}

JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudio_close(JNIEnv* e, jclass c, jint h) {
    InStream* st = get_in(h);
    if (!st) return 0;
    pthread_mutex_lock(&st->m);
    st->running = 0;
    AAudioStream* s = st->s;
    jint r = 0;
    if (s) { r = (jint)fn_closeStream(s); st->s = NULL; }
    pthread_mutex_unlock(&st->m);
    return r;
}

/* Blocks until `len` bytes were read, the stream is stopped/closed, or an error occurs.
 * The AAudio read itself uses a short timeout and the stream lock is released between
 * slices, so stop/close are never blocked for long. */
JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudio_read(JNIEnv* env, jclass c, jint h, jbyteArray buf, jint off, jint len) {
    InStream* st = get_in(h);
    if (!st) return -1;
    if (len <= 0) return 0;
    jbyte* tmp = (jbyte*)malloc((size_t)len);
    if (!tmp) return -2;
    int total = 0;
    jint err = 0;
    while (total + 1 < len) {
        pthread_mutex_lock(&st->m);
        if (!st->s || !st->running) { pthread_mutex_unlock(&st->m); break; }
        aaudio_result_t r = fn_read(st->s, tmp + total, (len - total) / 2, 20000000LL);
        pthread_mutex_unlock(&st->m);
        if (r < 0) { err = (jint)r; break; }
        total += (int)r * 2;
    }
    if (total > 0) (*env)->SetByteArrayRegion(env, buf, off, total, tmp);
    free(tmp);
    if (total == 0 && err) return err;
    return total;
}

#define MAX_OUTPUT_STREAMS 16
#define QUEUE_BUFFERS      4

typedef struct {
    SLObjectItf  engineObj;
    SLEngineItf  engine;
    SLObjectItf  mixObj;
    SLObjectItf  playerObj;
    SLPlayItf    play;
    SLAndroidSimpleBufferQueueItf bq;
    int32_t      channels;
    int32_t      frameSize;
    int16_t*     bufs[QUEUE_BUFFERS];
    int32_t      bufBytes;
    int32_t      writeBuf;
} OutputCtx;

static OutputCtx* g_outputs[MAX_OUTPUT_STREAMS];

JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudioOutput_open(JNIEnv* e, jclass c, jint rate, jint channels, jint frames) {
    int slot = -1;
    for (int i = 0; i < MAX_OUTPUT_STREAMS; i++)
        if (!g_outputs[i]) { slot = i; break; }
    if (slot < 0) return -200;

    OutputCtx* ctx = (OutputCtx*)calloc(1, sizeof(OutputCtx));
    if (!ctx) return -201;
    ctx->channels  = channels > 0 ? channels : 2;
    ctx->frameSize = ctx->channels * 2;
    ctx->bufBytes  = (frames > 0 ? frames : 960) * ctx->frameSize;
    for (int i = 0; i < QUEUE_BUFFERS; i++) {
        ctx->bufs[i] = (int16_t*)calloc(1, ctx->bufBytes);
        if (!ctx->bufs[i]) { free(ctx); return -202; }
    }

    if (slCreateEngine(&ctx->engineObj, 0, NULL, 0, NULL, NULL) != SL_RESULT_SUCCESS) goto fail;
    if ((*ctx->engineObj)->Realize(ctx->engineObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) goto fail;
    if ((*ctx->engineObj)->GetInterface(ctx->engineObj, SL_IID_ENGINE, &ctx->engine) != SL_RESULT_SUCCESS) goto fail;

    if ((*ctx->engine)->CreateOutputMix(ctx->engine, &ctx->mixObj, 0, NULL, NULL) != SL_RESULT_SUCCESS) goto fail;
    if ((*ctx->mixObj)->Realize(ctx->mixObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) goto fail;

    {
        SLDataLocator_AndroidSimpleBufferQueue bqLoc = {
            SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, QUEUE_BUFFERS
        };
        SLDataFormat_PCM pcmFmt = {
            SL_DATAFORMAT_PCM,
            (SLuint32)ctx->channels,
            (SLuint32)(rate * 1000),
            SL_PCMSAMPLEFORMAT_FIXED_16,
            SL_PCMSAMPLEFORMAT_FIXED_16,
            ctx->channels == 2
                ? (SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT)
                : SL_SPEAKER_FRONT_CENTER,
            SL_BYTEORDER_LITTLEENDIAN
        };
        SLDataSource audioSrc = { &bqLoc, &pcmFmt };
        SLDataLocator_OutputMix outLoc = { SL_DATALOCATOR_OUTPUTMIX, ctx->mixObj };
        SLDataSink audioSnk = { &outLoc, NULL };
        const SLInterfaceID ids[1]  = { SL_IID_ANDROIDSIMPLEBUFFERQUEUE };
        const SLboolean     reqs[1] = { SL_BOOLEAN_TRUE };

        if ((*ctx->engine)->CreateAudioPlayer(ctx->engine, &ctx->playerObj,
                &audioSrc, &audioSnk, 1, ids, reqs) != SL_RESULT_SUCCESS) goto fail;
    }

    if ((*ctx->playerObj)->Realize(ctx->playerObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) goto fail;
    if ((*ctx->playerObj)->GetInterface(ctx->playerObj, SL_IID_PLAY, &ctx->play) != SL_RESULT_SUCCESS) goto fail;
    if ((*ctx->playerObj)->GetInterface(ctx->playerObj, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &ctx->bq) != SL_RESULT_SUCCESS) goto fail;

    g_outputs[slot] = ctx;
    return slot;

fail:
    if (ctx->playerObj) (*ctx->playerObj)->Destroy(ctx->playerObj);
    if (ctx->mixObj)    (*ctx->mixObj)->Destroy(ctx->mixObj);
    if (ctx->engineObj) (*ctx->engineObj)->Destroy(ctx->engineObj);
    for (int i = 0; i < QUEUE_BUFFERS; i++) free(ctx->bufs[i]);
    free(ctx);
    return -300;
}

JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudioOutput_start(JNIEnv* e, jclass c, jint h) {
    if (h < 0 || h >= MAX_OUTPUT_STREAMS || !g_outputs[h]) return -1;
    return (jint)(*g_outputs[h]->play)->SetPlayState(g_outputs[h]->play, SL_PLAYSTATE_PLAYING);
}

JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudioOutput_stop(JNIEnv* e, jclass c, jint h) {
    if (h < 0 || h >= MAX_OUTPUT_STREAMS || !g_outputs[h]) return -1;
    return (jint)(*g_outputs[h]->play)->SetPlayState(g_outputs[h]->play, SL_PLAYSTATE_STOPPED);
}

JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudioOutput_close(JNIEnv* e, jclass c, jint h) {
    if (h < 0 || h >= MAX_OUTPUT_STREAMS || !g_outputs[h]) return 0;
    OutputCtx* ctx = g_outputs[h];
    (*ctx->playerObj)->Destroy(ctx->playerObj);
    (*ctx->mixObj)->Destroy(ctx->mixObj);
    (*ctx->engineObj)->Destroy(ctx->engineObj);
    for (int i = 0; i < QUEUE_BUFFERS; i++) free(ctx->bufs[i]);
    free(ctx);
    g_outputs[h] = NULL;
    return 0;
}

JNIEXPORT jint JNICALL
Java_de_maxhenkel_shim_NativeAudioOutput_write2(JNIEnv* env, jclass c,
                                                 jint h, jbyteArray buf,
                                                 jint off, jint len, jint frameSize) {
    if (h < 0 || h >= MAX_OUTPUT_STREAMS || !g_outputs[h]) return -1;
    OutputCtx* ctx = g_outputs[h];
    if (len <= 0) return 0;
    int copyLen = len < ctx->bufBytes ? len : ctx->bufBytes;
    int idx = ctx->writeBuf % QUEUE_BUFFERS;
    jbyte* d = (*env)->GetByteArrayElements(env, buf, NULL);
    if (!d) return -2;
    memcpy(ctx->bufs[idx], d + off, copyLen);
    (*env)->ReleaseByteArrayElements(env, buf, d, JNI_ABORT);
    SLresult r = (*ctx->bq)->Enqueue(ctx->bq, ctx->bufs[idx], (SLuint32)copyLen);
    if (r != SL_RESULT_SUCCESS) return -3;
    ctx->writeBuf++;
    return copyLen;
}
