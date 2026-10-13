#define _GNU_SOURCE

#include "vabackend.h"
#include "backend-common.h"
#include "nvenc.h"
#include "kernels.h"

#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <fcntl.h>
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <va/va_backend.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
#include <va/va_enc_hevc.h>
#if VA_CHECK_VERSION(1, 12, 0)
#include <va/va_enc_av1.h>
#endif

#include <drm_fourcc.h>
#include <dlfcn.h>

#include <unistd.h>
#include <sys/types.h>
#include <stdarg.h>

#include <time.h>

#ifndef __has_builtin
#define __has_builtin(x) 0
#endif

#ifndef __has_include
#define __has_include(x) 0
#endif

#ifndef CU_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_FD
#define CU_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_FD ((CUexternalMemoryHandleType)7)
#endif

#if __has_include(<pthread_np.h>)
#include <pthread_np.h>
#define gettid pthread_getthreadid_np
#define HAVE_GETTID 1
#endif

#ifndef HAVE_GETTID
#include <sys/syscall.h>
/* Bionic and glibc >= 2.30 declare gettid() system call wrapper in unistd.h and
 * has a definition for it */
#ifdef __BIONIC__
#define HAVE_GETTID 1
#elif !defined(__GLIBC_PREREQ)
#define HAVE_GETTID 0
#elif !__GLIBC_PREREQ(2,30)
#define HAVE_GETTID 0
#else
#define HAVE_GETTID 1
#endif
#endif

pid_t nv_gettid(void)
{
#if HAVE_GETTID
    return gettid();
#else
    return syscall(__NR_gettid);
#endif
}

static pthread_mutex_t concurrency_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t instances;
static uint32_t max_instances;

static CudaFunctions *cu;
static CuvidFunctions *cv;
static NvencFunctions *nv;
static bool cudaInitSuccess;

extern const NVCodec __start_nvd_codecs[];
extern const NVCodec __stop_nvd_codecs[];

static FILE *LOG_OUTPUT;
bool nvdLoggingEnabled = false;
static FILE *STATS_OUTPUT;
static bool LOG_DEBUG_ENABLED;
static bool SINGLE_BUFFER_FORCED;

// Destination for the statistics dump: the dedicated stats log if one was opened
// (NVD_STATS_LOG), otherwise the regular log stream. Used by the stats subsystem.
FILE *nvStatsOutput(void) {
    return STATS_OUTPUT != NULL ? STATS_OUTPUT : LOG_OUTPUT;
}

// Fallback byte ceiling for the detached backing-image cache when the GPU's
// total VRAM cannot be queried. When it can, the default scales with the
// device instead: totalVram/64 (~1.6%), clamped to [64 MiB, 512 MiB]. The
// image-count limit below is the primary bound (it matches the cache's
// purpose: keep the last N frames alive across a stream switch, whatever
// their resolution); the byte ceiling is a safety net so those N frames
// can't pin an outsized share of a small card's VRAM.
static const uint64_t DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES = 128ULL * 1024ULL * 1024ULL;
static const uint64_t MIN_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES = 64ULL * 1024ULL * 1024ULL;
static const uint64_t MAX_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES = 512ULL * 1024ULL * 1024ULL;
// How many 5s windows destroyContext() waits for a resolve thread to exit. The
// thread drains its queue before exiting, so one window can be too short on a
// loaded GPU; giving up means nvTerminate() has to abandon the whole driver
// instance, which is a far worse outcome than waiting a little longer.
#define RESOLVE_THREAD_JOIN_ATTEMPTS 6
static const uint32_t DEFAULT_MAX_DETACHED_BACKING_IMAGES = 16;

/* Smallest surface height we are willing to advertise for zero-copy DMA-BUF
 * export.
 *
 * NVIDIA's block-linear DRM format modifier encodes the GOB block height, and
 * that is picked from each *plane's* height. A 4:2:0 chroma plane is half the
 * luma height, so below a threshold chroma lands in a smaller block-height
 * bucket than luma and the two planes carry genuinely different modifiers.
 * Measured against this driver the two converge at exactly luma height 172,
 * independent of width and identical for NV12 and P010 (see
 * tests/test_export_layout.c).
 *
 * Below the threshold there is no VADRMPRIMESurfaceDescriptor we can emit that
 * is both correct and safe for real clients:
 *   - one object per plane (the default export) reports the true modifiers,
 *     but Chromium does CHECK_EQ(objects[0].modifier, objects[i].modifier) in
 *     ExportVASurfaceAsNativePixmapDmaBufUnwrapped — a GPU-process abort, not
 *     a recoverable error;
 *   - a single object (NVD_SINGLE_BUFFER) has room for exactly one modifier,
 *     so the chroma plane gets described with luma's tiling and decodes to
 *     green macroblocks.
 *
 * So we advertise a floor at (rounded up to a GOB-friendly 176) and clients
 * transparently fall back to software for sub-QCIF content rather than getting
 * a crash or corruption. This matches the mitigation in upstream issue #440. */
#define MIN_EXPORTABLE_SURFACE_HEIGHT 176

static int gpu = -1;
static enum {
    EGL, DIRECT
} backend = DIRECT;

const NVFormatInfo formatsInfo[] =
{
    [NV_FORMAT_NONE] = {0},
    [NV_FORMAT_NV12] = {1, 2, DRM_FORMAT_NV12,     false, false, {{1, DRM_FORMAT_R8,       {0,0}}, {2, DRM_FORMAT_RG88,   {1,1}}},                            {VA_FOURCC_NV12, VA_LSB_FIRST,   12, 0,0,0,0,0}},
    [NV_FORMAT_P010] = {2, 2, DRM_FORMAT_P010,     true,  false, {{1, DRM_FORMAT_R16,      {0,0}}, {2, DRM_FORMAT_RG1616, {1,1}}},                            {VA_FOURCC_P010, VA_LSB_FIRST,   24, 0,0,0,0,0}},
    [NV_FORMAT_P012] = {2, 2, DRM_FORMAT_P012,     true,  false, {{1, DRM_FORMAT_R16,      {0,0}}, {2, DRM_FORMAT_RG1616, {1,1}}},                            {VA_FOURCC_P012, VA_LSB_FIRST,   24, 0,0,0,0,0}},
    [NV_FORMAT_P016] = {2, 2, DRM_FORMAT_P016,     true,  false, {{1, DRM_FORMAT_R16,      {0,0}}, {2, DRM_FORMAT_RG1616, {1,1}}},                            {VA_FOURCC_P016, VA_LSB_FIRST,   24, 0,0,0,0,0}},
    [NV_FORMAT_444P] = {1, 3, DRM_FORMAT_YUV444,   false, true,  {{1, DRM_FORMAT_R8,       {0,0}}, {1, DRM_FORMAT_R8,     {0,0}}, {1, DRM_FORMAT_R8, {0,0}}}, {VA_FOURCC_444P, VA_LSB_FIRST,   24, 0,0,0,0,0}},
#if VA_CHECK_VERSION(1, 20, 0)
    [NV_FORMAT_Q416] = {2, 3, DRM_FORMAT_INVALID,  true,  true,  {{1, DRM_FORMAT_R16,      {0,0}}, {1, DRM_FORMAT_R16,    {0,0}}, {1, DRM_FORMAT_R16,{0,0}}}, {VA_FOURCC_Q416, VA_LSB_FIRST,   48, 0,0,0,0,0}},
#endif
    [NV_FORMAT_ARGB] = {1, 1, DRM_FORMAT_ARGB8888, false, false, {{4, DRM_FORMAT_ARGB8888, {0,0}}},                            {VA_FOURCC_ARGB, VA_LSB_FIRST,   32, 0,0,0,0,0}},
};

static NVFormat nvFormatFromVaFormat(uint32_t fourcc) {
    for (uint32_t i = NV_FORMAT_NONE + 1; i < ARRAY_SIZE(formatsInfo); i++) {
        if (formatsInfo[i].vaFormat.fourcc == fourcc) {
            return i;
        }
    }
    return NV_FORMAT_NONE;
}

static bool isRgbFourcc(uint32_t fourcc) {
    return fourcc == VA_FOURCC_ARGB ||
           fourcc == VA_FOURCC_XRGB ||
           fourcc == VA_FOURCC_ABGR ||
           fourcc == VA_FOURCC_XBGR ||
           fourcc == VA_FOURCC_RGBA ||
           fourcc == VA_FOURCC_RGBX ||
           fourcc == VA_FOURCC_BGRA ||
           fourcc == VA_FOURCC_BGRX;
}

static NVFormat nvFormatFromSurfaceFourcc(uint32_t fourcc) {
    if (isRgbFourcc(fourcc)) {
        return NV_FORMAT_ARGB;
    }
    return nvFormatFromVaFormat(fourcc);
}

/* Map an internal surface fourcc to one that DMA-BUF importers actually
 * understand, for use as VADRMPRIMESurfaceDescriptor::fourcc.
 *
 * Firefox's DMABufSurfaceYUV::ImportPRIMESurfaceDescriptor only handles NV12,
 * YV12, P010 and P016, and Chromium's ExportVASurfaceAsNativePixmapDmaBuf only
 * NV12, P010, IMC3 and ARGB. Neither knows P012, and neither rejects it
 * cleanly — Firefox silently mis-imports and Chromium bails out of zero-copy.
 *
 * P012 and P016 are the same two-plane 16-bit-container layout; they differ
 * only in how many of the container's bits are significant, and in both the
 * samples are left-aligned so the unused low bits read as zero. Describing a
 * P012 surface as P016 is therefore lossless for an importer, and it is what
 * makes 12-bit HEVC/VP9 usable in a browser at all. The surface itself is still
 * reported as P012 through vaQueryImageFormats and the surface attributes, so
 * clients that do understand the distinction keep seeing it.
 *
 * Takes and returns a DRM fourcc — which for these formats is numerically the
 * same code as the VA fourcc. */
uint32_t nvExportableFourcc(uint32_t fourcc) {
    if (fourcc == DRM_FORMAT_P012) {
        return DRM_FORMAT_P016;
    }
    return fourcc;
}

static const char *fourccString(uint32_t fourcc, char out[5]) {
    out[0] = (char) (fourcc & 0xff);
    out[1] = (char) ((fourcc >> 8) & 0xff);
    out[2] = (char) ((fourcc >> 16) & 0xff);
    out[3] = (char) ((fourcc >> 24) & 0xff);
    out[4] = '\0';
    return out;
}

static void cacheBackingImageFdStat(BackingImage *img, int index) {
    if (img == NULL || index < 0 || index >= 4 || img->fds[index] < 0) {
        return;
    }

    struct stat s;
    if (fstat(img->fds[index], &s) == 0) {
        img->st_dev[index] = s.st_dev;
        img->st_ino[index] = s.st_ino;
    }
}

static bool backingImageFdMatchesStat(const BackingImage *img, const struct stat *fdStat, int index) {
    return img->fds[index] >= 0 &&
           img->st_dev[index] == fdStat->st_dev &&
           img->st_ino[index] == fdStat->st_ino;
}

static bool backingImageMatchesImport(BackingImage *img, const struct stat *fdStat, NVFormat format, uint32_t width, uint32_t height) {
    if (img == NULL || img->isExternalBuffer || img->borrowedCudaResources ||
        img->format != format || img->width != width || img->height != height) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        if (backingImageFdMatchesStat(img, fdStat, i)) {
            return true;
        }
    }
    return false;
}

static BackingImage *retainBackingImageByFd(NVDriver *drv, int fd, NVFormat format, uint32_t width, uint32_t height) {
    struct stat fdStat;
    if (fd < 0 || fstat(fd, &fdStat) != 0) {
        return NULL;
    }

    BackingImage *ret = NULL;
    pthread_mutex_lock(&drv->imagesMutex);
    ARRAY_FOR_EACH(BackingImage*, img, &drv->images)
        if (backingImageMatchesImport(img, &fdStat, format, width, height)) {
            ret = img;
            atomic_fetch_add(&ret->borrowCount, 1);
            break;
        }
    END_FOR_EACH
    pthread_mutex_unlock(&drv->imagesMutex);

    return ret;
}

__attribute__ ((constructor))
static void init() {
    char *nvdLog = getenv("NVD_LOG");
    if (nvdLog != NULL) {
        if (strcmp(nvdLog, "1") == 0) {
            LOG_OUTPUT = stdout;
        } else {
            LOG_OUTPUT = fopen(nvdLog, "a");
            if (LOG_OUTPUT == NULL) {
                LOG_OUTPUT = stdout;
            }
        }
    }
    /* Single source of truth for "is anyone listening", read by LOG_ENABLED()
     * on hot paths. LOG_OUTPUT is only ever assigned here, in this constructor,
     * so it cannot go stale. */
    nvdLoggingEnabled = LOG_OUTPUT != NULL;

    char *nvdLogVerbose = getenv("NVD_LOG_VERBOSE");
    /* Verbose without a destination is pointless work — logger() would just
     * drop it — so fold the destination check in here and let LOG_DEBUG's
     * guard reject it before evaluating any arguments. */
    LOG_DEBUG_ENABLED = LOG_OUTPUT != NULL &&
                        nvdLogVerbose != NULL && strcmp(nvdLogVerbose, "0") != 0;
    // Global toggle read once here (like every other NVD_* env) instead of via a
    // getenv on each surface allocation in the direct backend.
    SINGLE_BUFFER_FORCED = getenv("NVD_SINGLE_BUFFER") != NULL;
    char *nvdStats = getenv("NVD_STATS");
    if (nvdStats != NULL && strcmp(nvdStats, "0") != 0) {
        char *nvdStatsLog = getenv("NVD_STATS_LOG");
        if (nvdStatsLog != NULL) {
            STATS_OUTPUT = fopen(nvdStatsLog, "a");
            if (STATS_OUTPUT == NULL) {
                STATS_OUTPUT = stdout;
            }
        } else if (LOG_OUTPUT != NULL) {
            STATS_OUTPUT = LOG_OUTPUT;
        } else {
            STATS_OUTPUT = stdout;
        }
    }

    char *nvdGpu = getenv("NVD_GPU");
    if (nvdGpu != NULL) {
        gpu = atoi(nvdGpu);
    }

    char *nvdMaxInstances = getenv("NVD_MAX_INSTANCES");
    if (nvdMaxInstances != NULL) {
        max_instances = atoi(nvdMaxInstances);
    }

    char *nvdBackend = getenv("NVD_BACKEND");
    if (nvdBackend != NULL) {
        if (strncmp(nvdBackend, "direct", 6) == 0) {
            backend = DIRECT;
        } else if (strncmp(nvdBackend, "egl", 6) == 0) {
            backend = EGL;
        }
    }

#ifdef __linux__
    //try to detect the Firefox sandbox and skip loading CUDA if detected
    int fd = open("/proc/version", O_RDONLY);
    if (fd < 0) {
        LOG("ERROR: Potential Firefox sandbox detected, failing to init!");
        LOG("If running in Firefox, set env var MOZ_DISABLE_RDD_SANDBOX=1 to disable sandbox.");
        //exit here so we don't init CUDA, unless an env var has been set to force us to init even though we've detected a sandbox
        if (getenv("NVD_FORCE_INIT") == NULL) {
            return;
        }
    } else {
        //we're not in a sandbox
        //continue as normal
        close(fd);
    }
#endif

    //initialise the CUDA and NVDEC functions
    int ret = cuda_load_functions(&cu, NULL);
    if (ret != 0) {
        cu = NULL;
        LOG("Failed to load CUDA functions");
        return;
    }
    ret = cuvid_load_functions(&cv, NULL);
    if (ret != 0) {
        cv = NULL;
        LOG("Failed to load NVDEC functions");
        return;
    }

    /* Load NVENC functions (optional — encoding won't work without it but decode still will) */
    if (!nvenc_load(&nv)) {
        LOG("NVENC not available, encoding support disabled");
        /* nv is already NULL from nvenc_load on failure */
    }

    //Not really much we can do here to abort the loading of the library
    cudaInitSuccess = !CHECK_CUDA_RESULT(cu->cuInit(0));
    if (!cudaInitSuccess) {
        LOG("CUDA init failed — encode-only mode via IPC helper");
    }
}

__attribute__ ((destructor))
static void cleanup() {
    nvenc_unload(&nv);
    if (cv != NULL) {
        cuvid_free_functions(&cv);
    }
    if (cu != NULL) {
        cuda_free_functions(&cu);
    }
}


#ifndef __has_attribute
#define __has_attribute(x) 0
#endif

#if __has_attribute(gnu_printf) || (defined(__GNUC__) && !defined(__clang__))
__attribute((format(gnu_printf, 4, 5)))
#endif
void logger(const char *filename, const char *function, int line, const char *msg, ...) {
    if (LOG_OUTPUT == 0) {
        return;
    }

    va_list argList;
    char formattedMessage[1024];

    va_start(argList, msg);
    vsnprintf(formattedMessage, 1024, msg, argList);
    va_end(argList);

    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);

    fprintf(LOG_OUTPUT, "%10ld.%09ld [%d-%d] %s:%4d %24s %s\n", (long)tp.tv_sec, tp.tv_nsec, getpid(), nv_gettid(), filename, line, function, formattedMessage);
    fflush(LOG_OUTPUT);
}

bool nvdLogDebugEnabled(void) {
    return LOG_DEBUG_ENABLED;
}

bool nvdSingleBufferForced(void) {
    return SINGLE_BUFFER_FORCED;
}

static uint64_t parseEnvU64(const char *name, uint64_t fallback) {
    const char *value = getenv(name);
    if (value == NULL || value[0] == '\0') {
        return fallback;
    }

    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 10);
    if (end == value || *end != '\0') {
        LOG("Ignoring invalid %s=%s", name, value);
        return fallback;
    }

    return parsed;
}

// Default byte ceiling for the detached backing-image cache, derived from the
// GPU's total VRAM: totalVram/64 clamped to [64 MiB, 512 MiB]. Computed once at
// init (deterministic per machine) -- deliberately NOT from *free* VRAM, which
// is a device-wide value shared with every other process and would make the
// cache size race with whatever else the GPU is running. ffnvcodec's loader
// doesn't expose cuDeviceTotalMem, so resolve it from the already-loaded
// libcuda; if anything fails, fall back to the fixed default.
static uint64_t defaultMaxDetachedBackingImageBytes(int cudaGpuId) {
    typedef CUresult CUDAAPI tcuDeviceTotalMem_l(size_t *bytes, CUdevice dev);

    if (cu == NULL || cu->cuDeviceGet == NULL) {
        return DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES;
    }

    // libcuda is already loaded by cuda_load_functions; RTLD_NOLOAD just takes
    // another reference to it without touching the filesystem.
    void *libcuda = dlopen("libcuda.so.1", RTLD_NOW | RTLD_NOLOAD);
    if (libcuda == NULL) {
        libcuda = dlopen("libcuda.so.1", RTLD_NOW);
    }
    if (libcuda == NULL) {
        return DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES;
    }

    uint64_t ret = DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES;
    tcuDeviceTotalMem_l *deviceTotalMem = (tcuDeviceTotalMem_l *) dlsym(libcuda, "cuDeviceTotalMem_v2");
    CUdevice dev = 0;
    size_t totalVram = 0;
    if (deviceTotalMem != NULL &&
        cu->cuDeviceGet(&dev, cudaGpuId >= 0 ? cudaGpuId : 0) == CUDA_SUCCESS &&
        deviceTotalMem(&totalVram, dev) == CUDA_SUCCESS && totalVram > 0) {
        ret = totalVram / 64;
        if (ret < MIN_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES) {
            ret = MIN_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES;
        } else if (ret > MAX_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES) {
            ret = MAX_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES;
        }
        LOG("Detached backing-image cache ceiling: %llu bytes (total VRAM %zu bytes)",
            (unsigned long long) ret, totalVram);
    }

    dlclose(libcuda);
    return ret;
}

bool checkCudaErrors(CUresult err, const char *file, const char *function, const int line) {
    if (CUDA_SUCCESS != err) {
        const char *errStr = NULL;
        cu->cuGetErrorString(err, &errStr);
        logger(file, function, line, "CUDA ERROR '%s' (%d)\n", errStr, err);
        return true;
    }
    return false;
}

void appendBuffer(AppendableBuffer *ab, const void *buf, uint64_t size) {
  if (ab->buf == NULL) {
      ab->allocated = size*2;
      ab->buf = memalign(16, ab->allocated);
      ab->size = 0;
  } else if (ab->size + size > ab->allocated) {
      while (ab->size + size > ab->allocated) {
        ab->allocated += ab->allocated >> 1;
      }
      void *nb = memalign(16, ab->allocated);
      memcpy(nb, ab->buf, ab->size);
      free(ab->buf);
      ab->buf = nb;
  }
  memcpy(PTROFF(ab->buf, ab->size), buf, size);
  ab->size += size;
}

static void freeBuffer(AppendableBuffer *ab) {
  if (ab->buf != NULL) {
      free(ab->buf);
      ab->buf = NULL;
      ab->size = 0;
      ab->allocated = 0;
  }
}

Object nvAllocateObject(NVDriver *drv, ObjectType type, size_t allocatePtrSize) {
    Object newObj = (Object) calloc(1, sizeof(struct Object_t));

    newObj->type = type;

    if (allocatePtrSize > 0) {
        newObj->obj = calloc(1, allocatePtrSize);
    }

    pthread_mutex_lock(&drv->objectCreationMutex);
    newObj->id = (++drv->nextObjId);
    add_element(&drv->objects, newObj);
    pthread_mutex_unlock(&drv->objectCreationMutex);

    return newObj;
}

static Object getObject(NVDriver *drv, ObjectType type, VAGenericID id) {
    Object ret = NULL;
    if (id != VA_INVALID_ID) {
        pthread_mutex_lock(&drv->objectCreationMutex);
        ARRAY_FOR_EACH(Object, o, &drv->objects)
            if (o->id == id && o->type == type) {
                ret = o;
                break;
            }
        END_FOR_EACH
        pthread_mutex_unlock(&drv->objectCreationMutex);
    }
    return ret;
}

void* nvGetObjectPtr(NVDriver *drv, ObjectType type, VAGenericID id) {
    if (id != VA_INVALID_ID) {
        Object o = getObject(drv, type, id);
        if (o != NULL) {
            return o->obj;
        }
    }
    return NULL;
}

NVSurface *nvGetSurface(NVDriver *drv, VASurfaceID id) {
    return nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, id);
}

NVBuffer *nvGetBuffer(NVDriver *drv, VABufferID id) {
    return nvGetObjectPtr(drv, OBJECT_TYPE_BUFFER, id);
}

static Object getObjectByPtr(NVDriver *drv, ObjectType type, void *ptr) {
    Object ret = NULL;
    if (ptr != NULL) {
        pthread_mutex_lock(&drv->objectCreationMutex);
        ARRAY_FOR_EACH(Object, o, &drv->objects)
            if (o->obj == ptr && o->type == type) {
                ret = o;
                break;
            }
        END_FOR_EACH
        pthread_mutex_unlock(&drv->objectCreationMutex);
    }
    return ret;
}
static void setSurfaceResolving(NVSurface *surface, bool resolving);

// Requires drv->objectCreationMutex to be held by the caller.
//
// This used to take the lock itself, but every caller already held it, so the
// nested acquisition only worked because objectCreationMutex is
// PTHREAD_MUTEX_RECURSIVE. Make that mutex an ordinary one and the next
// self-deadlock would hang a vaDestroyContext/vaTerminate. Naming the
// requirement and keeping the body lock-free makes the constraint visible and
// keeps the function usable if the mutex type is ever changed. deleteObject()
// below has the same contract.
static void finishContextSurfacesLocked(NVDriver *drv, VAContextID context) {
    // A resolver can exit without publishing a frame. Once it has joined,
    // release every remaining waiter through the normal condition broadcasts.
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->type == OBJECT_TYPE_SURFACE) {
            NVSurface *surface = (NVSurface*) o->obj;
            if (surface->contextId == context) {
                setSurfaceResolving(surface, false);
            }
        }
    END_FOR_EACH
}

static void deleteObject(NVDriver *drv, VAGenericID id) {
    if (id == VA_INVALID_ID) {
        return;
    }

    pthread_mutex_lock(&drv->objectCreationMutex);
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->id == id) {
            remove_element_at(&drv->objects, o_idx);
            free(o->obj);
            free(o);
            //we've found the object, no need to continue
            break;
        }
    END_FOR_EACH
    pthread_mutex_unlock(&drv->objectCreationMutex);
}

static bool destroyContext(NVContext *nvCtx) {
    NVDriver *drv = nvCtx->drv;

    if (drv != NULL && drv->cudaAvailable) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), false);
    }

    if (nvCtx->isEncode) {
        nvenc_dispatch_destroy_context(drv, nvCtx);
        if (drv != NULL && drv->cudaAvailable) {
            CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), false);
        }
        return true;
    }

    // Join on whether the resolve thread was actually started, not on decoder !=
    // NULL: a decode context whose decoder was destroyed and failed to recreate
    // (recreateDecoderForSurface) leaves decoder == NULL with the resolve thread
    // still running. Guarding on decoder would skip the join and free nvCtx out
    // from under the live thread. VideoProc contexts never start the thread, so
    // the flag stays false for them.
    if (nvCtx->resolveThreadStarted) {
        LOG("Signaling resolve thread to exit");
        struct timespec timeout;
        clock_gettime(CLOCK_REALTIME, &timeout);
        timeout.tv_sec += 5;
        pthread_mutex_lock(&nvCtx->resolveMutex);
        nvCtx->exiting = true;
        pthread_cond_signal(&nvCtx->resolveCondition);
        pthread_mutex_unlock(&nvCtx->resolveMutex);

        // The thread now drains whatever is still queued before it exits, so a
        // single 5s wait can be shorter than the remaining work on a loaded
        // GPU. Give it several attempts: bailing out here is expensive, because
        // nvTerminate() cannot free anything while the thread is still running
        // and has to abandon the whole driver instance instead.
        int ret;
        int attempts = 0;
        do {
            LOG("Waiting for resolve thread to exit");
            ret = pthread_timedjoin_np(nvCtx->resolveThread, NULL, &timeout);
            if (ret != 0) {
                clock_gettime(CLOCK_REALTIME, &timeout);
                timeout.tv_sec += 5;
            }
            attempts++;
        } while (ret != 0 && attempts < RESOLVE_THREAD_JOIN_ATTEMPTS);

        LOG("Finished waiting for resolve thread with %d after %d attempt(s)", ret, attempts);
        if (ret != 0) {
            // Keep the context and its buffers alive while the resolver may
            // still be using them. A later destroy attempt can retry the join.
            return false;
        }
        nvCtx->resolveThreadStarted = false;
    }
    free(nvCtx->surfaceQueue);
    nvCtx->surfaceQueue = NULL;

    free(nvCtx->codecData);
    nvCtx->codecData = NULL;

    freeBuffer(&nvCtx->sliceOffsets);
    freeBuffer(&nvCtx->bitstreamBuffer);

    if (drv != NULL && drv->cudaAvailable) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), false);
    }

    // videoProcCondition is initialised for every context, so destroy it for
    // every context. Destroying it only for VideoProc entries leaked one
    // condition variable per decode context.
    pthread_cond_destroy(&nvCtx->videoProcCondition);

    return true;
}

// Called with objectCreationMutex held. A VideoProc call can wait for a source
// produced by another context, so it must not hold that mutex while running.
static void finishVideoProcCalls(NVDriver *drv, NVContext *nvCtx, VAContextID context) {
    if (nvCtx->entrypoint != VAEntrypointVideoProc) {
        return;
    }
    nvCtx->videoProcDestroying = true;
    // Let an active blit finish before clearing its target. Then wake any
    // BeginPicture call waiting for an earlier, unrendered VideoProc picture.
    while (nvCtx->activeVideoProcRenders != 0) {
        pthread_cond_wait(&nvCtx->videoProcCondition, &drv->objectCreationMutex);
    }
    finishContextSurfacesLocked(drv, context);
    while (nvCtx->activeVideoProcCalls != 0) {
        pthread_cond_wait(&nvCtx->videoProcCondition, &drv->objectCreationMutex);
    }
}

static void endVideoProcCall(NVDriver *drv, NVContext *nvCtx, bool rendered) {
    pthread_mutex_lock(&drv->objectCreationMutex);
    if (rendered) {
        nvCtx->activeVideoProcRenders--;
    }
    nvCtx->activeVideoProcCalls--;
    pthread_cond_broadcast(&nvCtx->videoProcCondition);
    pthread_mutex_unlock(&drv->objectCreationMutex);
}

static void finishDecodeCalls(NVDriver *drv, NVContext *nvCtx) {
    nvCtx->decodeDestroying = true;
    while (nvCtx->activeDecodeCalls != 0) {
        pthread_cond_wait(&nvCtx->videoProcCondition, &drv->objectCreationMutex);
    }
}

static void endDecodeCall(NVDriver *drv, NVContext *nvCtx) {
    pthread_mutex_lock(&drv->objectCreationMutex);
    nvCtx->activeDecodeCalls--;
    pthread_cond_broadcast(&nvCtx->videoProcCondition);
    pthread_mutex_unlock(&drv->objectCreationMutex);
}

static bool deleteAllObjects(NVDriver *drv) {
    pthread_mutex_lock(&drv->objectCreationMutex);
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->type == OBJECT_TYPE_CONTEXT) {
            NVContext *nvCtx = (NVContext*) o->obj;
            finishVideoProcCalls(drv, nvCtx, o->id);
            if (nvCtx->entrypoint != VAEntrypointVideoProc) {
                finishDecodeCalls(drv, nvCtx);
            }
            if (!destroyContext(nvCtx)) {
                pthread_mutex_unlock(&drv->objectCreationMutex);
                return false;
            }
            if (nvCtx->entrypoint != VAEntrypointVideoProc) {
                finishContextSurfacesLocked(drv, o->id);
            }
        }
    END_FOR_EACH

    // Backing images still point to their surfaces. Release them only after all
    // resolver threads have stopped, and before freeing the surface objects.
    drv->backend->destroyAllBackingImage(drv);
    while (drv->objects.size > 0) {
        Object o = get_element_at(&drv->objects, 0);
        deleteObject(drv, o->id);
    }
    pthread_mutex_unlock(&drv->objectCreationMutex);
    return true;
}

NVSurface* nvSurfaceFromSurfaceId(NVDriver *drv, VASurfaceID surf) {
    Object obj = getObject(drv, OBJECT_TYPE_SURFACE, surf);
    if (obj != NULL) {
        NVSurface *suf = (NVSurface*) obj->obj;
        return suf;
    }
    return NULL;
}

static void touchPictureIdx(NVDriver *drv, NVSurface *surface) {
    __atomic_store_n(&surface->pictureIdxLastUsed,
                     __atomic_add_fetch(&drv->pictureIdxUseCounter, 1, __ATOMIC_RELAXED),
                     __ATOMIC_RELAXED);
}

int pictureIdxFromSurfaceId(NVDriver *drv, VASurfaceID surfId) {
    NVSurface *surf = nvSurfaceFromSurfaceId(drv, surfId);
    if (surf != NULL) {
        //a reference frame counts as a use, so it isn't the first index reclaimed
        if (surf->pictureIdx >= 0) {
            touchPictureIdx(drv, surf);
        }
        return surf->pictureIdx;
    }
    return -1;
}

static void setSurfaceResolving(NVSurface *surface, bool resolving);
static void waitSurfaceResolved(NVSurface *surface);
static void releasePictureIdxLocked(NVDriver *drv, NVSurface *surface);

static cudaVideoCodec vaToCuCodec(VAProfile profile) {
    for (const NVCodec *c = __start_nvd_codecs; c < __stop_nvd_codecs; c++) {
        cudaVideoCodec cvc = c->computeCudaCodec(profile);
        if (cvc != cudaVideoCodec_NONE) {
            return cvc;
        }
    }

    return cudaVideoCodec_NONE;
}

static bool doesGPUSupportCodec(cudaVideoCodec codec, int bitDepth, cudaVideoChromaFormat chromaFormat, uint32_t *width, uint32_t *height)
{
    CUVIDDECODECAPS videoDecodeCaps = {
        .eCodecType      = codec,
        .eChromaFormat   = chromaFormat,
        .nBitDepthMinus8 = bitDepth - 8
    };

    CHECK_CUDA_RESULT_RETURN(cv->cuvidGetDecoderCaps(&videoDecodeCaps), false);

    if (width != NULL) {
        *width = videoDecodeCaps.nMaxWidth;
    }
    if (height != NULL) {
        *height = videoDecodeCaps.nMaxHeight;
    }
    return (videoDecodeCaps.bIsSupported == 1);
}

static void* resolveSurfaces(void *param) {
    NVContext *ctx = (NVContext*) param;
    NVDriver *drv = ctx->drv;
    if (CHECK_CUDA_RESULT(cu->cuCtxPushCurrent(drv->cudaContext))) {
        pthread_mutex_lock(&ctx->resolveMutex);
        ctx->resolveThreadFailed = true;
        while (ctx->surfaceQueueReadIdx != ctx->surfaceQueueWriteIdx) {
            NVSurface *surface = ctx->surfaceQueue[ctx->surfaceQueueReadIdx];
            ctx->surfaceQueueReadIdx = (ctx->surfaceQueueReadIdx + 1) % ctx->surfaceQueueCapacity;
            setSurfaceResolving(surface, false);
        }
        pthread_cond_broadcast(&ctx->resolveCondition);
        pthread_mutex_unlock(&ctx->resolveMutex);
        return NULL;
    }

    LOG("[RT] Resolve thread for %p started", ctx);
    for (;;) {
        //wait for frame on queue
        pthread_mutex_lock(&ctx->resolveMutex);
        while (ctx->surfaceQueueReadIdx == ctx->surfaceQueueWriteIdx && !ctx->exiting) {
            pthread_cond_wait(&ctx->resolveCondition, &ctx->resolveMutex);
        }
        //A context can be destroyed while FFmpeg still holds decoded frames.
        //Resolve every queued surface before the decoder is destroyed so those
        //frames retain their backing images for a later vaGetImage call.
        if (ctx->surfaceQueueReadIdx == ctx->surfaceQueueWriteIdx) {
            pthread_mutex_unlock(&ctx->resolveMutex);
            goto out;
        }
        NVSurface *surface = ctx->surfaceQueue[ctx->surfaceQueueReadIdx++];
        if (ctx->surfaceQueueReadIdx >= ctx->surfaceQueueCapacity) {
            ctx->surfaceQueueReadIdx = 0;
        }
        pthread_mutex_unlock(&ctx->resolveMutex);

        CUdeviceptr deviceMemory = (CUdeviceptr) NULL;
        unsigned int pitch = 0;

        //map frame
        CUVIDPROCPARAMS procParams = {
            .progressive_frame = surface->progressiveFrame,
            .top_field_first = surface->topFieldFirst,
            .second_field = surface->secondField
        };

        //LOG("Mapping surface %d", surface->pictureIdx);
        if (surface->decodeFailed || CHECK_CUDA_RESULT(cv->cuvidMapVideoFrame(ctx->decoder, surface->pictureIdx, &deviceMemory, &pitch, &procParams))) {
            setSurfaceResolving(surface, false);
            continue;
        }
        //LOG("Mapped surface %d to %p (%d)", surface->pictureIdx, (void*)deviceMemory, pitch);

        //update cuarray
        nvStatsIncrement(drv, NV_STAT_RESOLVE_FRAMES);
        drv->backend->exportCudaPtr(drv, deviceMemory, surface, pitch);
        //LOG("Surface %d exported", surface->pictureIdx);
        //unmap frame

        CHECK_CUDA_RESULT(cv->cuvidUnmapVideoFrame(ctx->decoder, deviceMemory));
    }
out:
    // Clear resolving flag on any surfaces still in the queue so that
    // waitSurfaceResolved() doesn't hang if called after this thread exits.
    // This can happen when the context is destroyed while surfaces are still
    // in the resolve queue, then those surfaces are destroyed afterward.
    pthread_mutex_lock(&ctx->resolveMutex);
    while (ctx->surfaceQueueReadIdx != ctx->surfaceQueueWriteIdx) {
        NVSurface *surface = ctx->surfaceQueue[ctx->surfaceQueueReadIdx++];
        if (ctx->surfaceQueueReadIdx >= ctx->surfaceQueueCapacity) {
            ctx->surfaceQueueReadIdx = 0;
        }
        setSurfaceResolving(surface, false);
    }
    pthread_mutex_unlock(&ctx->resolveMutex);

    //release the decoder here to prevent multiple threads attempting it
    if (ctx->decoder != NULL) {
        CUresult result = cv->cuvidDestroyDecoder(ctx->decoder);
        ctx->decoder = NULL;
        if (result != CUDA_SUCCESS) {
            LOG("cuvidDestroyDecoder failed: %d", result);
        }
    }
    LOG("[RT] Resolve thread for %p exiting", ctx);
    return NULL;
}


/* Every profile this fork can encode, in advertisement order. What the local
 * GPU actually accepts is decided per profile by nvenc_is_encode_profile_supported()
 * against the capability probe; this is just the candidate set.
 *
 * Used both to top up the decode-derived profile list (nvQueryConfigProfiles2)
 * and to build the whole list in encode-only mode, where there is no decode
 * side to derive anything from. */
static const VAProfile encodeProfileCandidates[] = {
    VAProfileH264ConstrainedBaseline, VAProfileH264Main, VAProfileH264High,
    VAProfileH264High10,
    VAProfileHEVCMain, VAProfileHEVCMain10, VAProfileHEVCMain422_10,
    VAProfileHEVCMain444, VAProfileHEVCMain444_10,
    VAProfileAV1Profile0,
};

static VAStatus nvQueryConfigProfiles(
        VADriverContextP ctx,
        VAProfile *profile_list,	/* out */
        int *num_profiles			/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    //now filter out the codecs we don't support
    for (int i = 0; i < drv->profileCount; i++) {
        profile_list[i] = drv->profiles[i];
    }

    *num_profiles = drv->profileCount;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvQueryConfigProfiles2(
        VADriverContextP ctx,
        VAProfile *profile_list,	/* out */
        int *num_profiles			/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    int profiles = 0;
    if (doesGPUSupportCodec(cudaVideoCodec_MPEG2, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileMPEG2Simple;
        profile_list[profiles++] = VAProfileMPEG2Main;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_MPEG4, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileMPEG4Simple;
        profile_list[profiles++] = VAProfileMPEG4AdvancedSimple;
        profile_list[profiles++] = VAProfileMPEG4Main;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_VC1, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileVC1Simple;
        profile_list[profiles++] = VAProfileVC1Main;
        profile_list[profiles++] = VAProfileVC1Advanced;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_H264, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileH264Main;
        profile_list[profiles++] = VAProfileH264High;
        profile_list[profiles++] = VAProfileH264ConstrainedBaseline;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_JPEG, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileJPEGBaseline;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_H264_SVC, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileH264StereoHigh;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_H264_MVC, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileH264MultiviewHigh;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileHEVCMain;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_VP8, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileVP8Version0_3;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_VP9, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileVP9Profile0; //color depth: 8 bit, 4:2:0
    }
    if (doesGPUSupportCodec(cudaVideoCodec_AV1, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileAV1Profile0;
    }

    if (drv->supports16BitSurface) {
        if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 10, cudaVideoChromaFormat_420, NULL, NULL)) {
            profile_list[profiles++] = VAProfileHEVCMain10;
        }
        if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 12, cudaVideoChromaFormat_420, NULL, NULL)) {
            profile_list[profiles++] = VAProfileHEVCMain12;
        }
        if (doesGPUSupportCodec(cudaVideoCodec_VP9, 10, cudaVideoChromaFormat_420, NULL, NULL)) {
            profile_list[profiles++] = VAProfileVP9Profile2; //color depth: 10–12 bit, 4:2:0
        }
    }

    if (drv->supports444Surface) {
        if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 8, cudaVideoChromaFormat_444, NULL, NULL)) {
            profile_list[profiles++] = VAProfileHEVCMain444;
        }
        if (doesGPUSupportCodec(cudaVideoCodec_VP9, 8, cudaVideoChromaFormat_444, NULL, NULL)) {
            profile_list[profiles++] = VAProfileVP9Profile1; //color depth: 8 bit, 4:2:2, 4:4:0, 4:4:4
        }
        if (doesGPUSupportCodec(cudaVideoCodec_AV1, 8, cudaVideoChromaFormat_444, NULL, NULL)) {
            profile_list[profiles++] = VAProfileAV1Profile1;
        }

#if VA_CHECK_VERSION(1, 20, 0)
        if (drv->supports16BitSurface) {
            if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 10, cudaVideoChromaFormat_444, NULL, NULL)) {
                profile_list[profiles++] = VAProfileHEVCMain444_10;
            }
            if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 12, cudaVideoChromaFormat_444, NULL, NULL)) {
                profile_list[profiles++] = VAProfileHEVCMain444_12;
            }
            if (doesGPUSupportCodec(cudaVideoCodec_VP9, 10, cudaVideoChromaFormat_444, NULL, NULL)) {
                profile_list[profiles++] = VAProfileVP9Profile3; //color depth: 10–12 bit, 4:2:2, 4:4:0, 4:4:4
            }
        }
#endif
    }

    // Nvidia decoder doesn't support 422 chroma layout
#if 0
    if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 10, cudaVideoChromaFormat_422, NULL, NULL)) {
        profile_list[profiles++] = VAProfileHEVCMain422_10;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 12, cudaVideoChromaFormat_422, NULL, NULL)) {
        profile_list[profiles++] = VAProfileHEVCMain422_12;
    }
#endif

    //now filter out the codecs we don't support
    for (int i = 0; i < profiles; i++) {
        if (vaToCuCodec(profile_list[i]) == cudaVideoCodec_NONE) {
            for (int x = i; x < profiles-1; x++) {
                profile_list[x] = profile_list[x+1];
            }
            profiles--;
            i--;
        }
    }

    /* Everything above enumerates what NVDEC can *decode*. Profiles that NVENC
     * can encode but NVDEC cannot decode would otherwise never appear here, and
     * since both Chromium and GStreamer enumerate profiles first and only then
     * ask for entrypoints, an encode-only profile that is missing from this
     * list is unreachable no matter what nvQueryConfigEntrypoints would say.
     *
     * Concretely this is what hid H.264 High10 (no decode branch at all) and
     * HEVC Main422_10 (decode is #if 0'd out above because NVDEC has no 4:2:2
     * support) on hardware whose encoder handles both. */
    if (drv->nvencAvailable) {
        nvenc_probe_caps(drv);
        for (size_t i = 0; i < ARRAY_SIZE(encodeProfileCandidates); i++) {
            const VAProfile candidate = encodeProfileCandidates[i];
            if (!nvenc_is_encode_profile_supported(drv, candidate)) {
                continue;
            }
            bool alreadyListed = false;
            for (int j = 0; j < profiles; j++) {
                if (profile_list[j] == candidate) { alreadyListed = true; break; }
            }
            if (alreadyListed) {
                continue;
            }
            if (profiles >= MAX_PROFILES - 1) { //leave room for VAProfileNone
                LOG("Profile list full, cannot advertise encode profile %d", candidate);
                break;
            }
            profile_list[profiles++] = candidate;
        }
    }

    profile_list[profiles++] = VAProfileNone;

    *num_profiles = profiles;

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvQueryConfigEntrypoints(
        VADriverContextP ctx,
        VAProfile profile,
        VAEntrypoint  *entrypoint_list,	/* out */
        int *num_entrypoints			/* out */
    )
{
    if (profile == VAProfileNone) {
        entrypoint_list[0] = VAEntrypointVideoProc;
        *num_entrypoints = 1;
        return VA_STATUS_SUCCESS;
    }

    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    int count = 0;

    /* Decode entrypoint — supported for all profiles that have a codec (requires CUDA) */
    if (drv->cudaAvailable && vaToCuCodec(profile) != cudaVideoCodec_NONE) {
        entrypoint_list[count++] = VAEntrypointVLD;
    }

    /* Encode entrypoint — supported for H.264 / HEVC / AV1 profiles that
     * (a) the fork implements, AND (b) the runtime NVENC probe confirmed
     * this box actually accepts. Probing is lazy; the check falls back to
     * the historical hardcoded list until first call. */
    if (drv->nvencAvailable) {
        nvenc_probe_caps(drv);
        if (nvenc_is_encode_profile_supported(drv, profile)) {
            entrypoint_list[count++] = VAEntrypointEncSlice;
        }
    }

    *num_entrypoints = count;

    return VA_STATUS_SUCCESS;
}

static void nvGetConfigAttributesDecode(
        NVDriver *drv,
        VAProfile profile,
        VAConfigAttrib *attrib_list,
        int num_attribs
    )
{
    for (int i = 0; i < num_attribs; i++)
    {
        if (attrib_list[i].type == VAConfigAttribRTFormat)
        {
            attrib_list[i].value = VA_RT_FORMAT_YUV420;
            switch (profile) {
            case VAProfileHEVCMain12:
            case VAProfileVP9Profile2:
                attrib_list[i].value |= VA_RT_FORMAT_YUV420_12;
                // Fall-through
            case VAProfileHEVCMain10:
            case VAProfileAV1Profile0:
                attrib_list[i].value |= VA_RT_FORMAT_YUV420_10;
                break;

            case VAProfileHEVCMain444_12:
            case VAProfileVP9Profile3:
                attrib_list[i].value |= VA_RT_FORMAT_YUV444_12 | VA_RT_FORMAT_YUV420_12;
                // Fall-through
            case VAProfileHEVCMain444_10:
            case VAProfileAV1Profile1:
                attrib_list[i].value |= VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV420_10;
                // Fall-through
            case VAProfileHEVCMain444:
            case VAProfileVP9Profile1:
                attrib_list[i].value |= VA_RT_FORMAT_YUV444;
                break;
            default:
                //do nothing
                break;
            }

            if (!drv->supports16BitSurface) {
                attrib_list[i].value &= ~(VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12);
            }
            if (!drv->supports444Surface) {
                attrib_list[i].value &= ~(VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12);
            }
        }
        else if (attrib_list[i].type == VAConfigAttribMaxPictureWidth)
        {
            doesGPUSupportCodec(vaToCuCodec(profile), 8, cudaVideoChromaFormat_420, &attrib_list[i].value, NULL);
        }
        else if (attrib_list[i].type == VAConfigAttribMaxPictureHeight)
        {
            doesGPUSupportCodec(vaToCuCodec(profile), 8, cudaVideoChromaFormat_420, NULL, &attrib_list[i].value);
        }
        else
        {
            /* The VA-API contract is that an attribute the driver does not
             * implement comes back as VA_ATTRIB_NOT_SUPPORTED. Leaving the
             * caller's value untouched means a client that pre-fills the array
             * reads its own request back and concludes we support it. */
            LOG("unhandled config attribute: %d", attrib_list[i].type);
            attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
        }
    }
}

/* nvGetConfigAttributesEncode moved to src/nvenc_dispatch.c (see nvenc.h). */

static VAStatus nvGetConfigAttributes(
        VADriverContextP ctx,
        VAProfile profile,
        VAEntrypoint entrypoint,
        VAConfigAttrib *attrib_list,	/* in/out */
        int num_attribs
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    if (entrypoint == VAEntrypointVideoProc && profile == VAProfileNone) {
        for (int i = 0; i < num_attribs; i++) {
            if (attrib_list[i].type == VAConfigAttribRTFormat) {
                attrib_list[i].value = VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_RGB32;
                if (drv->supports16BitSurface) {
                    attrib_list[i].value |= VA_RT_FORMAT_YUV420_10;
                }
            } else {
                LOG("unhandled vpp config attribute: %d", attrib_list[i].type);
                attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
            }
        }
        return VA_STATUS_SUCCESS;
    }

    if (entrypoint == VAEntrypointEncSlice) {
        nvenc_probe_caps(drv);
        if (!drv->nvencAvailable || !nvenc_is_encode_profile_supported(drv, profile)) {
            return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
        }
        nvGetConfigAttributesEncode(drv, profile, attrib_list, num_attribs);
        return VA_STATUS_SUCCESS;
    }

    if (entrypoint != VAEntrypointVLD) {
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }

    if (vaToCuCodec(profile) == cudaVideoCodec_NONE) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    nvGetConfigAttributesDecode(drv, profile, attrib_list, num_attribs);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateConfig(
        VADriverContextP ctx,
        VAProfile profile,
        VAEntrypoint entrypoint,
        VAConfigAttrib *attrib_list,
        int num_attribs,
        VAConfigID *config_id		/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    if (entrypoint == VAEntrypointEncSlice) {
        return nvenc_dispatch_create_config(drv, profile, entrypoint,
                                            attrib_list, num_attribs, config_id);
    }

    //LOG("got profile: %d with %d attributes", profile, num_attribs);
    cudaVideoCodec cudaCodec = vaToCuCodec(profile);

    if (entrypoint == VAEntrypointVideoProc && profile == VAProfileNone) {
        Object obj = nvAllocateObject(drv, OBJECT_TYPE_CONFIG, sizeof(NVConfig));
        NVConfig *cfg = (NVConfig*) obj->obj;
        cfg->profile = profile;
        cfg->entrypoint = entrypoint;
        cfg->cudaCodec = cudaVideoCodec_NONE;
        cfg->chromaFormat = cudaVideoChromaFormat_420;
        cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
        cfg->bitDepth = 8;
        *config_id = obj->id;
        return VA_STATUS_SUCCESS;
    }

    if (cudaCodec == cudaVideoCodec_NONE) {
        //we don't support this yet
        LOG("Profile not supported: %d", profile);
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    if (entrypoint != VAEntrypointVLD) {
        LOG("Entrypoint not supported: %d", entrypoint);
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }

    Object obj = nvAllocateObject(drv, OBJECT_TYPE_CONFIG, sizeof(NVConfig));
    NVConfig *cfg = (NVConfig*) obj->obj;
    cfg->profile = profile;
    cfg->entrypoint = entrypoint;

    for (int i = 0; i < num_attribs; i++) {
        LOG("Config attrib[%d]: type=%d, value=0x%x", i, attrib_list[i].type, attrib_list[i].value);
    }

    cfg->cudaCodec = cudaCodec;
    cfg->chromaFormat = cudaVideoChromaFormat_420;
    cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
    cfg->bitDepth = 8;
    uint32_t rtFormat = 0;
    for (int i = 0; i < num_attribs; i++) {
        if (attrib_list[i].type == VAConfigAttribRTFormat) {
            rtFormat = attrib_list[i].value;
            break;
        }
    }

    if (drv->supports16BitSurface) {
        switch(cfg->profile) {
        case VAProfileHEVCMain10:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->bitDepth = 10;
            break;
        case VAProfileHEVCMain12:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->bitDepth = 12;
            break;
        case VAProfileVP9Profile2:
        case VAProfileAV1Profile0:
            /* AV1 Profile 0 supports both 8-bit and 10-bit.
             * If RTFormat is specified, use it to decide.
             * Otherwise default to 8-bit (NV12) for maximum compatibility. */
            /* Pick the higher bit depth only when the plain 8-bit YUV420 bit is
             * NOT also set. The capability mask we advertise for AV1 Profile0 is
             * (VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10); a client echoing
             * that back means "either", so default to 8-bit rather than forcing
             * a 10-bit (P016) decoder onto an 8-bit stream. */
            if (rtFormat != 0 && !(rtFormat & VA_RT_FORMAT_YUV420)) {
                if ((rtFormat & VA_RT_FORMAT_YUV420_12) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
                    cfg->bitDepth = 12;
                } else if ((rtFormat & VA_RT_FORMAT_YUV420_10) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
                    cfg->bitDepth = 10;
                } else {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
                    cfg->bitDepth = 8;
                }
            } else {
                cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
                cfg->bitDepth = 8;
            }
            break;
        default:
            break;
        }
    }

    if (drv->supports444Surface) {
        switch(cfg->profile) {
        case VAProfileHEVCMain444:
        case VAProfileVP9Profile1:
        case VAProfileAV1Profile1:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 8;
            break;
        default:
            break;
        }
    }

    if (drv->supports444Surface && drv->supports16BitSurface) {
        switch(cfg->profile) {
        case VAProfileHEVCMain444_10:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 10;
            break;
        case VAProfileHEVCMain444_12:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 12;
            break;
        case VAProfileVP9Profile3:
        case VAProfileAV1Profile1:
            // If the user provides an RTFormat, we can use that to identify which decoder
            // configuration is appropriate. If a format is not required here, the caller
            // must pass render targets to createContext so we can use those to establish
            // the surface format and bit depth.
            if (rtFormat != 0) {
                if ((rtFormat & VA_RT_FORMAT_YUV444_12) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
                    cfg->chromaFormat = cudaVideoChromaFormat_444;
                    cfg->bitDepth = 12;
                } else if ((rtFormat & VA_RT_FORMAT_YUV444_10) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
                    cfg->chromaFormat = cudaVideoChromaFormat_444;
                    cfg->bitDepth = 10;
                } else if ((rtFormat & VA_RT_FORMAT_YUV444) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444;
                    cfg->chromaFormat = cudaVideoChromaFormat_444;
                    cfg->bitDepth = 8;
                } else {
                    /* Fallback to 8-bit 4:2:0 if they only asked for YUV420 but on a 4:4:4 profile? 
                     * Unlikely, but let's be safe. */
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
                    cfg->chromaFormat = cudaVideoChromaFormat_420;
                    cfg->bitDepth = 8;
                }
            } else {
                /* Default to 10-bit 4:2:0 as it's the safest fallback for these high-end profiles */
                cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
                cfg->chromaFormat = cudaVideoChromaFormat_420;
                cfg->bitDepth = 10;
            }
            break;
        default:
            break;
        }
    }

    *config_id = obj->id;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvDestroyConfig(
        VADriverContextP ctx,
        VAConfigID config_id
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    deleteObject(drv, config_id);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvQueryConfigAttributes(
        VADriverContextP ctx,
        VAConfigID config_id,
        VAProfile *profile,		/* out */
        VAEntrypoint *entrypoint, 	/* out */
        VAConfigAttrib *attrib_list,	/* out */
        int *num_attribs		/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVConfig *cfg = (NVConfig*) nvGetObjectPtr(drv, OBJECT_TYPE_CONFIG, config_id);

    if (cfg == NULL) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if (cfg->entrypoint == VAEntrypointVideoProc) {
        *profile = cfg->profile;
        *entrypoint = cfg->entrypoint;
        int i = 0;
        attrib_list[i].value = VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_RGB32;
        attrib_list[i].type = VAConfigAttribRTFormat;
        if (drv->supports16BitSurface) {
            attrib_list[i].value |= VA_RT_FORMAT_YUV420_10;
        }
        i++;
        *num_attribs = i;
        return VA_STATUS_SUCCESS;
    }

    *profile = cfg->profile;
    *entrypoint = cfg->entrypoint;

    if (cfg->isEncode) {
        return nvenc_dispatch_query_config_attributes(cfg, attrib_list, num_attribs);
    }

    int i = 0;
    attrib_list[i].value = VA_RT_FORMAT_YUV420;
    attrib_list[i].type = VAConfigAttribRTFormat;
    switch (cfg->profile) {
    case VAProfileHEVCMain12:
    case VAProfileVP9Profile2:
        attrib_list[i].value |= VA_RT_FORMAT_YUV420_12;
        // Fall-through
    case VAProfileHEVCMain10:
    case VAProfileAV1Profile0:
        attrib_list[i].value |= VA_RT_FORMAT_YUV420_10;
        break;

    case VAProfileHEVCMain444_12:
    case VAProfileVP9Profile3:
        attrib_list[i].value |= VA_RT_FORMAT_YUV444_12 | VA_RT_FORMAT_YUV420_12;
        // Fall-through
    case VAProfileHEVCMain444_10:
    case VAProfileAV1Profile1:
        attrib_list[i].value |= VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV420_10;
        // Fall-through
    case VAProfileHEVCMain444:
    case VAProfileVP9Profile1:
        attrib_list[i].value |= VA_RT_FORMAT_YUV444;
        break;
    default:
        //do nothing
        break;
    }

    if (!drv->supports16BitSurface) {
        attrib_list[i].value &= ~(VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12);
    }
    if (!drv->supports444Surface) {
        attrib_list[i].value &= ~(VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12);
    }

    i++;
    *num_attribs = i;
    return VA_STATUS_SUCCESS;
}

typedef struct {
    bool valid;
    uint32_t memoryType;
    uint32_t pixelFormat;
    uint32_t width;
    uint32_t height;
    uint32_t dataSize;
    uint32_t numPlanes;
    uint32_t pitches[4];
    uint32_t offsets[4];
    int fds[4];
    uint32_t numFds;
} ImportedSurface;

static void initImportedSurface(ImportedSurface *imported) {
    memset(imported, 0, sizeof(*imported));
    for (int i = 0; i < 4; i++) {
        imported->fds[i] = -1;
    }
}

static void parseSurfaceImportAttributes(VASurfaceAttrib *attribList, unsigned int numAttribs, ImportedSurface *imported) {
    initImportedSurface(imported);
    void *externalDescriptor = NULL;

    for (unsigned int i = 0; i < numAttribs; i++) {
        switch (attribList[i].type) {
        case VASurfaceAttribMemoryType:
            imported->memoryType = (uint32_t) attribList[i].value.value.i;
            break;
        case VASurfaceAttribExternalBufferDescriptor:
            externalDescriptor = attribList[i].value.value.p;
            break;
        case VASurfaceAttribPixelFormat:
            imported->pixelFormat = (uint32_t) attribList[i].value.value.i;
            break;
        default:
            break;
        }
    }

    if (externalDescriptor == NULL) {
        return;
    }

    if ((imported->memoryType & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) != 0) {
        VASurfaceAttribExternalBuffers *ext = (VASurfaceAttribExternalBuffers*) externalDescriptor;
        imported->pixelFormat = ext->pixel_format != 0 ? ext->pixel_format : imported->pixelFormat;
        imported->width = ext->width;
        imported->height = ext->height;
        imported->dataSize = ext->data_size;
        imported->numPlanes = ext->num_planes;
        imported->numFds = ext->num_buffers;
        if (imported->numPlanes > 4 || imported->numFds == 0 || imported->numFds > 4 || ext->buffers == NULL) {
            imported->valid = false;
            return;
        }
        for (uint32_t i = 0; i < imported->numPlanes; i++) {
            imported->pitches[i] = ext->pitches[i];
            imported->offsets[i] = ext->offsets[i];
        }
        for (uint32_t i = 0; i < imported->numFds; i++) {
            imported->fds[i] = (int) ext->buffers[i];
        }
        imported->valid = true;
    } else if ((imported->memoryType & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) != 0) {
        VADRMPRIMESurfaceDescriptor *desc = (VADRMPRIMESurfaceDescriptor*) externalDescriptor;
        imported->pixelFormat = desc->fourcc;
        imported->width = desc->width;
        imported->height = desc->height;
        imported->numFds = desc->num_objects;
        if (desc->num_layers == 0 || desc->num_layers > 4 || imported->numFds == 0 || imported->numFds > 4) {
            imported->valid = false;
            return;
        }
        for (uint32_t i = 0; i < imported->numFds; i++) {
            imported->fds[i] = desc->objects[i].fd;
            imported->dataSize += desc->objects[i].size;
        }
        // A planar surface may be described either as one layer holding every
        // plane, or as several single-plane layers (e.g. NV12 as separate Y and
        // UV layers). Flatten all layers into one plane list so chroma isn't
        // dropped when the client uses the multi-layer form.
        uint32_t planeIdx = 0;
        for (uint32_t l = 0; l < desc->num_layers; l++) {
            for (uint32_t p = 0; p < desc->layers[l].num_planes; p++) {
                if (planeIdx >= 4) {
                    imported->valid = false;
                    return;
                }
                imported->pitches[planeIdx] = desc->layers[l].pitch[p];
                imported->offsets[planeIdx] = desc->layers[l].offset[p];
                planeIdx++;
            }
        }
        imported->numPlanes = planeIdx;
        imported->valid = planeIdx > 0;
    }
}

static bool importExternalBackingToCuda(NVDriver *drv, BackingImage *img) {
    if (img->fds[0] < 0 || img->totalSize == 0) {
        return false;
    }

    int importFd = dup(img->fds[0]);
    if (importFd < 0) {
        return false;
    }

    CUDA_EXTERNAL_MEMORY_HANDLE_DESC extMemDesc = {
        .type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD,
        .handle.fd = importFd,
        .flags = 0,
        .size = img->totalSize
    };
    LOG_DEBUG("Importing external memory to CUDA: fd=%d size=%u", importFd, img->totalSize);
    if (CHECK_CUDA_RESULT(drv->cu->cuImportExternalMemory(&img->extMem, &extMemDesc))) {
        // libcuda takes ownership of importFd and closes it even when the import
        // fails (observed with 615.71.09). Closing it again here races with other
        // threads that may already have reused the descriptor number.
        return false;
    }
    img->isSingleBuffer = true;

    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mipmapArrayDesc = {
            .arrayDesc = {
                .Width = img->width >> fmtInfo->plane[i].ss.x,
                .Height = img->height >> fmtInfo->plane[i].ss.y,
                .Depth = 0,
                .Format = fmtInfo->bppc == 1 ? CU_AD_FORMAT_UNSIGNED_INT8 : CU_AD_FORMAT_UNSIGNED_INT16,
                .NumChannels = fmtInfo->plane[i].channelCount,
                .Flags = 0
            },
            .numLevels = 1,
            .offset = (unsigned long long) img->offsets[i]
        };
        if (CHECK_CUDA_RESULT(drv->cu->cuExternalMemoryGetMappedMipmappedArray(&img->cudaImages[i].mipmapArray, img->extMem, &mipmapArrayDesc)) ||
            CHECK_CUDA_RESULT(drv->cu->cuMipmappedArrayGetLevel(&img->arrays[i], img->cudaImages[i].mipmapArray, 0))) {
            goto fail;
        }
    }

    return true;

fail:
    // Release the CUDA arrays/mipmaps created so far and the external memory
    // object; the caller only frees the BackingImage struct and its fds.
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (img->arrays[i] != NULL) {
            CHECK_CUDA_RESULT(drv->cu->cuArrayDestroy(img->arrays[i]));
            img->arrays[i] = NULL;
        }
        if (img->cudaImages[i].mipmapArray != NULL) {
            CHECK_CUDA_RESULT(drv->cu->cuMipmappedArrayDestroy(img->cudaImages[i].mipmapArray));
            img->cudaImages[i].mipmapArray = NULL;
        }
    }
    if (img->extMem != NULL) {
        CHECK_CUDA_RESULT(drv->cu->cuDestroyExternalMemory(img->extMem));
        img->extMem = NULL;
    }
    return false;
}

static bool importExternalBufferToCuda(NVDriver *drv, BackingImage *img) {
    if (img->fds[0] < 0 || img->totalSize == 0 || drv->cu->cuExternalMemoryGetMappedBuffer == NULL) {
        return false;
    }

    int importFd = dup(img->fds[0]);
    if (importFd < 0) {
        return false;
    }

    CUDA_EXTERNAL_MEMORY_HANDLE_DESC extMemDesc = {
        .type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD,
        .handle.fd = importFd,
        .flags = 0,
        .size = img->totalSize
    };
    if (CHECK_CUDA_RESULT(drv->cu->cuImportExternalMemory(&img->extMem, &extMemDesc))) {
        // libcuda takes ownership of importFd and closes it even when the import
        // fails (observed with 615.71.09). Closing it again here races with other
        // threads that may already have reused the descriptor number.
        return false;
    }

    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bufferDesc = {
        .offset = 0,
        .size = img->totalSize,
        .flags = 0
    };
    if (CHECK_CUDA_RESULT(drv->cu->cuExternalMemoryGetMappedBuffer(&img->externalDevicePtr, img->extMem, &bufferDesc))) {
        CHECK_CUDA_RESULT(drv->cu->cuDestroyExternalMemory(img->extMem));
        img->extMem = NULL;
        return false;
    }

    img->externalDeviceSize = img->totalSize;
    img->isSingleBuffer = true;
    char fourcc[5];
    LOG_DEBUG("Imported external %s surface as CUDA mapped buffer", fourccString((uint32_t) img->fourcc, fourcc));
    return true;
}

static bool mapExternalBacking(BackingImage *img) {
    if (img->fds[0] < 0 || img->totalSize == 0) {
        return false;
    }

    img->externalMapping = mmap(NULL, img->totalSize, PROT_READ | PROT_WRITE, MAP_SHARED, img->fds[0], 0);
    if (img->externalMapping == MAP_FAILED) {
        img->externalMapping = NULL;
        return false;
    }
    img->externalMappingSize = img->totalSize;
    return true;
}

static BackingImage *createImportedBackingImage(NVDriver *drv, const ImportedSurface *imported, uint32_t width, uint32_t height) {
    NVFormat format = nvFormatFromSurfaceFourcc(imported->pixelFormat);
    if (format == NV_FORMAT_NONE || imported->numPlanes == 0 || imported->fds[0] < 0) {
        return NULL;
    }

    BackingImage *img = calloc(1, sizeof(BackingImage));
    if (img == NULL) {
        return NULL;
    }
    for (int i = 0; i < 4; i++) {
        img->fds[i] = -1;
    }

    img->isExternalBuffer = true;
    img->format = format;
    img->width = width;
    img->height = height;
    img->fourcc = (int) imported->pixelFormat;
    img->totalSize = imported->dataSize;
    for (uint32_t i = 0; i < imported->numFds && i < 4; i++) {
        img->fds[i] = dup(imported->fds[i]);
        if (img->fds[i] < 0) {
            goto fail;
        }
        cacheBackingImageFdStat(img, (int) i);
    }
    off_t realSize = lseek(img->fds[0], 0, SEEK_END);
    if (realSize > 0) {
        img->totalSize = (uint32_t) realSize;
        lseek(img->fds[0], 0, SEEK_SET);
    }
    for (uint32_t i = 0; i < imported->numPlanes && i < 4; i++) {
        img->strides[i] = (int) imported->pitches[i];
        img->offsets[i] = (int) imported->offsets[i];
        img->size[i] = imported->dataSize;
    }

    BackingImage *existing = retainBackingImageByFd(drv, imported->fds[0], format, width, height);
    if (existing != NULL) {
        nvBackingImageCopyColorMetadata(img, existing);
        const NVFormatInfo *fmtInfo = &formatsInfo[format];
        for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
            img->arrays[i] = existing->arrays[i];
            img->strides[i] = existing->strides[i];
            img->offsets[i] = existing->offsets[i];
            img->size[i] = existing->size[i];
            img->mods[i] = existing->mods[i];
        }
        img->totalSize = existing->totalSize != 0 ? existing->totalSize : existing->size[0];
        img->borrowedCudaResources = true;
        img->borrowedBackingImage = existing;
        LOG_DEBUG("Imported surface reused backing image color metadata: imported=%p backing=%p color_standard=%s(%d) full_range=%d",
            img, existing, nvColorStandardName(img->colorStandard), img->colorStandard, img->colorRangeFull);
        return img;
    }

    if (isRgbFourcc(imported->pixelFormat) && importExternalBufferToCuda(drv, img)) {
        return img;
    }

    if (mapExternalBacking(img)) {
        return img;
    }

    if (isRgbFourcc(imported->pixelFormat)) {
        char fourcc[5];
        LOG("Unable to mmap imported RGB surface %s", fourccString(imported->pixelFormat, fourcc));
        goto fail;
    }

    if (!importExternalBackingToCuda(drv, img)) {
        char fourcc[5];
        LOG("Unable to import external surface %s to CUDA", fourccString(imported->pixelFormat, fourcc));
        goto fail;
    }

    return img;

fail:
    for (int i = 0; i < 4; i++) {
        if (img->fds[i] >= 0) {
            close(img->fds[i]);
        }
    }
    if (img->externalMapping != NULL) {
        munmap(img->externalMapping, img->externalMappingSize);
    }
    free(img);
    return NULL;
}

static BackingImage *surfaceSyncBackingImage(NVSurface *surface) {
    if (surface == NULL || surface->backingImage == NULL) {
        return NULL;
    }
    if (surface->backingImage->borrowedBackingImage != NULL) {
        return surface->backingImage->borrowedBackingImage;
    }
    return surface->backingImage;
}

static void setSurfaceBackingImageResolving(NVSurface *surface, bool resolving) {
    BackingImage *img = surfaceSyncBackingImage(surface);
    if (img == NULL || !img->syncInitialized) {
        return;
    }

    pthread_mutex_lock(&img->mutex);
    img->resolving = resolving;
    if (!resolving) {
        pthread_cond_broadcast(&img->cond);
    }
    pthread_mutex_unlock(&img->mutex);
}

static void setSurfaceResolving(NVSurface *surface, bool resolving) {
    if (surface == NULL) {
        return;
    }

    setSurfaceBackingImageResolving(surface, resolving);

    pthread_mutex_lock(&surface->mutex);
    surface->resolving = resolving ? 1 : 0;
    if (!resolving) {
        pthread_cond_broadcast(&surface->cond);
    }
    pthread_mutex_unlock(&surface->mutex);
}

void nvSetSurfaceResolving(NVSurface *surface, bool resolving) {
    setSurfaceResolving(surface, resolving);
}

static void waitSurfaceResolved(NVSurface *surface) {
    if (surface == NULL) {
        return;
    }

    pthread_mutex_lock(&surface->mutex);
    while (surface->resolving) {
        pthread_cond_wait(&surface->cond, &surface->mutex);
    }
    pthread_mutex_unlock(&surface->mutex);

    BackingImage *img = surfaceSyncBackingImage(surface);
    if (img == NULL || !img->syncInitialized) {
        return;
    }

    pthread_mutex_lock(&img->mutex);
    while (img->resolving) {
        pthread_cond_wait(&img->cond, &img->mutex);
    }
    pthread_mutex_unlock(&img->mutex);
}

static void detachBackingImageFromSurface(NVDriver *drv, NVSurface *surface) {
    waitSurfaceResolved(surface);
    drv->backend->detachBackingImageFromSurface(drv, surface);
}

// The activeVideoProcCalls counter keeps a VideoProc *context* alive across
// vaDestroyContext(), but nothing kept its *surfaces* alive: nvRenderPicture()
// resolves pipeline->surface to an NVSurface and copySurfaceBackingImage() then
// dereferences it (src->backingImage, src->progressiveFrame, the colour metadata,
// and a full CUDA copy) with no pin. A vaDestroySurfaces() racing that blit
// freed the surface and detached the backing image the copy was reading.
// Call with objectCreationMutex held, so lookup, the destroy check and the
// reference acquisition are atomic with respect to vaDestroySurfaces().
static bool surfaceAcquireVideoProcRead(NVSurface *surface) {
    if (surface == NULL || surface->destroying) {
        return false;
    }
    atomic_fetch_add(&surface->videoProcReads, 1);
    return true;
}

static void surfaceReleaseVideoProcRead(NVSurface *surface) {
    if (surface == NULL) {
        return;
    }
    if (atomic_fetch_sub(&surface->videoProcReads, 1) == 1) {
        pthread_mutex_lock(&surface->mutex);
        pthread_cond_broadcast(&surface->cond);
        pthread_mutex_unlock(&surface->mutex);
    }
}

static void waitSurfaceUnusedByVideoProc(NVSurface *surface) {
    if (surface == NULL) {
        return;
    }

    pthread_mutex_lock(&surface->mutex);
    while (atomic_load(&surface->videoProcReads) != 0) {
        pthread_cond_wait(&surface->cond, &surface->mutex);
    }
    pthread_mutex_unlock(&surface->mutex);
}

static VAStatus nvCreateSurfaces2(
            VADriverContextP    ctx,
            unsigned int        format,
            unsigned int        width,
            unsigned int        height,
            VASurfaceID        *surfaces,
            unsigned int        num_surfaces,
            VASurfaceAttrib    *attrib_list,
            unsigned int        num_attribs
        )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    /* Surface attributes, and the request shape they describe.
     *
     * On the CUDA path this is a once-per-session call and logging it outright
     * costs nothing. A CUDA-less client allocates a surface per frame, so the
     * same six lines become the bulk of the log -- Steam at 60fps was emitting
     * four of them per frame. The default log therefore reports the request
     * shape only when it changes; NVD_LOG_VERBOSE=1 keeps every call, with the
     * full attribute and external-buffer breakdown. */
    uint32_t memType = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
    VASurfaceAttribExternalBuffers *extBuf = NULL;
    for (unsigned int a = 0; a < num_attribs; a++) {
        LOG_DEBUG("Surface attrib[%u]: type=%d, flags=0x%x, value_type=%d",
                  a, attrib_list[a].type, attrib_list[a].flags,
                  attrib_list[a].value.type);
        if (attrib_list[a].type == VASurfaceAttribMemoryType &&
            attrib_list[a].value.type == VAGenericValueTypeInteger) {
            memType = attrib_list[a].value.value.i;
            LOG_DEBUG("  MemoryType: 0x%x", memType);
        }
        if (attrib_list[a].type == VASurfaceAttribExternalBufferDescriptor &&
            attrib_list[a].value.type == VAGenericValueTypePointer) {
            extBuf = (VASurfaceAttribExternalBuffers*)attrib_list[a].value.value.p;
            if (extBuf) {
                LOG_DEBUG("  ExternalBuffers: %ux%u fmt=0x%x planes=%u bufs=%u size=%u",
                          extBuf->width, extBuf->height, extBuf->pixel_format,
                          extBuf->num_planes, extBuf->num_buffers, extBuf->data_size);
                for (unsigned int b = 0; b < extBuf->num_buffers && b < 4; b++) {
                    LOG_DEBUG("    buffer[%u] = %lu (fd or ptr)", b, (unsigned long)extBuf->buffers[b]);
                }
                for (unsigned int p = 0; p < extBuf->num_planes && p < 4; p++) {
                    LOG_DEBUG("    plane[%u]: pitch=%u offset=%u", p, extBuf->pitches[p], extBuf->offsets[p]);
                }
            }
        }
    }

    if (LOG_ENABLED()) {
        const NVENCSurfaceRequestLog request = {
            .width = width, .height = height, .format = format,
            .numSurfaces = num_surfaces, .memType = memType,
            .numAttribs = num_attribs,
        };
        if (nvenc_log_state_changed(&drv->loggedSurfaceRequest, &request, sizeof(request))) {
            LOG("nvCreateSurfaces2: %ux%u, format 0x%x, num_surfaces %u, memType 0x%x, %u attrib(s)",
                width, height, format, num_surfaces, memType, num_attribs);
        }
    }
    LOG_DEBUG("nvCreateSurfaces2: %ux%u, format 0x%x, num_surfaces %u",
              width, height, format, num_surfaces);
    ImportedSurface imported;
    parseSurfaceImportAttributes(attrib_list, num_attribs, &imported);
    const bool importSurface = imported.valid;
    uint32_t surfaceFourcc = importSurface ? imported.pixelFormat : 0;

    cudaVideoSurfaceFormat nvFormat;
    cudaVideoChromaFormat chromaFormat;
    int bitdepth;

    switch (format)
    {
    case VA_RT_FORMAT_YUV420:
        nvFormat = cudaVideoSurfaceFormat_NV12;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 8;
        break;
    case VA_RT_FORMAT_YUV420_10:
        nvFormat = cudaVideoSurfaceFormat_P016;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 10;
        break;
    case VA_RT_FORMAT_YUV420_12:
        nvFormat = cudaVideoSurfaceFormat_P016;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 12;
        break;
    case VA_RT_FORMAT_YUV444:
        nvFormat = cudaVideoSurfaceFormat_YUV444;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 8;
        break;
    case VA_RT_FORMAT_YUV444_10:
        nvFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 10;
        break;
    case VA_RT_FORMAT_YUV444_12:
        nvFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 12;
        break;
    case VA_RT_FORMAT_RGB32:
        nvFormat = cudaVideoSurfaceFormat_NV12;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 8;
        break;
    
    default:
        LOG("Unknown format: %X", format);
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }

    // If there is subsampled chroma make the size a multple of it
    switch(chromaFormat) {
        case cudaVideoChromaFormat_422:
            width = ROUND_UP(width, 2);
            break;
        case cudaVideoChromaFormat_420:
            width = ROUND_UP(width, 2);
            height = ROUND_UP(height, 2);
            break;
        default:
            // no change needed
            break;
    }

    if (drv->cudaAvailable) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
    }

    for (uint32_t i = 0; i < num_surfaces; i++) {
        Object surfaceObject = nvAllocateObject(drv, OBJECT_TYPE_SURFACE, sizeof(NVSurface));
        surfaces[i] = surfaceObject->id;
        NVSurface *suf = (NVSurface*) surfaceObject->obj;
        suf->width = width;
        suf->height = height;
        suf->format = nvFormat;
        suf->fourcc = surfaceFourcc != 0 ? (int) surfaceFourcc : (format == VA_RT_FORMAT_RGB32 ? VA_FOURCC_ARGB : 0);
        suf->pictureIdx = -1;
        suf->bitDepth = bitdepth;
        suf->contextId = VA_INVALID_ID;
        suf->chromaFormat = chromaFormat;
        suf->hostPixelData = NULL;
        suf->hostPixelSize = 0;
        suf->importedDmaBufFd = -1;
        suf->importedNumPlanes = 0;
        suf->importedDataSize = 0;
        pthread_mutex_init(&suf->mutex, NULL);
        pthread_cond_init(&suf->cond, NULL);

        /* Store imported DMA-BUF if provided via external buffer attribs */
        if (extBuf != NULL && extBuf->num_buffers > 0) {
            /* DRM_PRIME: buffers[] contains DMA-BUF fds.
             * dup() the fd so the surface owns its own copy. */
            if (memType & (VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)) {
                int srcFd = (int)extBuf->buffers[i < extBuf->num_buffers ? i : 0];
                suf->importedDmaBufFd = dup(srcFd);
                suf->importedNumPlanes = extBuf->num_planes;
                suf->importedDataSize = extBuf->data_size;
                for (uint32_t p = 0; p < extBuf->num_planes && p < 4; p++) {
                    suf->importedPitches[p] = extBuf->pitches[p];
                    suf->importedOffsets[p] = extBuf->offsets[p];
                }
                LOG("  Surface %u: imported DMA-BUF fd=%d (dup of %d), size=%u",
                    i, suf->importedDmaBufFd, srcFd, suf->importedDataSize);
            }
        }

        if (importSurface) {
            BackingImage *img = createImportedBackingImage(drv, &imported, width, height);
            if (img == NULL) {
                // Roll back every surface object allocated in this call, including
                // the current one, so a failed import doesn't leak them.
                for (uint32_t j = 0; j <= i; j++) {
                    NVSurface *rollbackSurface = (NVSurface*) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, surfaces[j]);
                    if (rollbackSurface != NULL && rollbackSurface->backingImage != NULL) {
                        detachBackingImageFromSurface(drv, rollbackSurface);
                    }
                    deleteObject(drv, surfaces[j]);
                }
                if (drv->cudaAvailable) {
                    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
                }
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
            }
            suf->backingImage = img;
            img->surface = suf;
            nvSurfaceCopyColorMetadataFromBackingImage(suf, img);
            char fourcc[5];
            LOG_DEBUG("Importing surface %ux%u, format %X/%s (%p) color_standard=%s(%d) full_range=%d",
                width, height, format, fourccString(surfaceFourcc, fourcc), suf,
                nvColorStandardName(suf->colorStandard), suf->colorStandard, suf->colorRangeFull);
        } else {
            /* In IPC encode-only mode, eagerly allocate the backing image now
             * so the surface has GPU memory that can be exported via DMA-BUF. */
            if (!drv->cudaAvailable && drv->backend != NULL) {
                drv->backend->realiseSurface(drv, suf);
            }

            LOG_DEBUG("Creating surface %ux%u, format %X (%p) dmabuf=%d backing=%p",
                width, height, format, suf, suf->importedDmaBufFd, suf->backingImage);
        }
    }

    if (drv->cudaAvailable) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateSurfaces(
        VADriverContextP ctx,
        int width,
        int height,
        int format,
        int num_surfaces,
        VASurfaceID *surfaces		/* out */
    )
{
    return nvCreateSurfaces2(ctx, format, width, height, surfaces, num_surfaces, NULL, 0);
}


static VAStatus nvDestroySurfaces(
        VADriverContextP ctx,
        VASurfaceID *surface_list,
        int num_surfaces
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    for (int i = 0; i < num_surfaces; i++) {
        pthread_mutex_lock(&drv->objectCreationMutex);
        NVSurface *surface = (NVSurface*) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, surface_list[i]);
        if (surface == NULL || surface->destroying) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }

        // Close the lookup-to-pin window before waiting. A VideoProc context
        // can retain this pointer between BeginPicture and RenderPicture.
        surface->destroying = true;
        ARRAY_FOR_EACH(Object, o, &drv->objects)
            if (o->type == OBJECT_TYPE_CONTEXT) {
                NVContext *nvCtx = (NVContext*) o->obj;
                if (nvCtx->codec != NULL && nvCtx->codec->surfaceDestroyed != NULL) {
                    nvCtx->codec->surfaceDestroyed(nvCtx, surface_list[i], surface);
                }
                // nvEndPicture may wait on the most recently queued surface before
                // resizing the decoder's display area; don't let it point at a
                // surface that is going away.
                if (nvCtx->lastQueuedSurface == surface) {
                    nvCtx->lastQueuedSurface = NULL;
                }
                if (nvCtx->entrypoint == VAEntrypointVideoProc && nvCtx->renderTarget == surface) {
                    // BeginPicture can leave a target resolving until RenderPicture.
                    // Once the target is retired, no new render can clear it.
                    if (nvCtx->activeVideoProcRenders == 0) {
                        setSurfaceResolving(surface, false);
                    }
                    nvCtx->renderTarget = NULL;
                }
            }
        END_FOR_EACH
        pthread_mutex_unlock(&drv->objectCreationMutex);

        LOG_DEBUG("Destroying surface %d (%p)", surface->pictureIdx, surface);

        if (!surface->hostPixelIsShm) {
            free(surface->hostPixelData);
        }
        surface->hostPixelData = NULL;

        if (surface->importedDmaBufFd >= 0) {
            close(surface->importedDmaBufFd);
            surface->importedDmaBufFd = -1;
        }

        // A VideoProc blit may still be reading this surface; let it finish
        // before the backing image is detached.
        waitSurfaceUnusedByVideoProc(surface);

        // detachBackingImageFromSurface() waits for an in-flight resolve first.
        // Encode-only mode has no backend to detach from.
        if (drv->backend != NULL) {
            detachBackingImageFromSurface(drv, surface);
        }

        /* Hand the NVDEC picture index back so the context can reuse it. Without
         * this a client that churns surfaces — Chromium's DmabufVideoFramePool
         * does, across resolution changes and pool resizes — exhausts the
         * context's 32 slots and every later vaBeginPicture fails with
         * VA_STATUS_ERROR_MAX_NUM_EXCEEDED. */
        pthread_mutex_lock(&drv->objectCreationMutex);
        releasePictureIdxLocked(drv, surface);
        pthread_mutex_unlock(&drv->objectCreationMutex);

        //the resolve is done, so the context can hand the picture index out again
        pthread_mutex_lock(&drv->objectCreationMutex);
        releasePictureIdxLocked(drv, surface);
        pthread_mutex_unlock(&drv->objectCreationMutex);

        deleteObject(drv, surface_list[i]);
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateContext(
        VADriverContextP ctx,
        VAConfigID config_id,
        int picture_width,
        int picture_height,
        int flag,
        VASurfaceID *render_targets,
        int num_render_targets,
        VAContextID *context		/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVConfig *cfg = (NVConfig*) nvGetObjectPtr(drv, OBJECT_TYPE_CONFIG, config_id);

    if (cfg == NULL) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if (cfg->entrypoint == VAEntrypointVideoProc) {
        Object contextObj = nvAllocateObject(drv, OBJECT_TYPE_CONTEXT, sizeof(NVContext));
        LOG("Creating VideoProc context id: %d", contextObj->id);

        NVContext *nvCtx = (NVContext*) contextObj->obj;
        nvCtx->drv = drv;
        nvCtx->decoder = NULL;
        nvCtx->profile = cfg->profile;
        nvCtx->entrypoint = cfg->entrypoint;
        nvCtx->width = picture_width;
        nvCtx->height = picture_height;
        nvCtx->codec = NULL;

        pthread_mutexattr_t attrib;
        pthread_mutexattr_init(&attrib);
        pthread_mutexattr_settype(&attrib, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&nvCtx->surfaceCreationMutex, &attrib);
        pthread_mutexattr_destroy(&attrib);

        pthread_mutex_init(&nvCtx->resolveMutex, NULL);
        pthread_cond_init(&nvCtx->resolveCondition, NULL);
        pthread_cond_init(&nvCtx->videoProcCondition, NULL);

        *context = contextObj->id;
        return VA_STATUS_SUCCESS;
    }

    LOG("Creating context with %d render targets, at %dx%d (encode=%d)",
        num_render_targets, picture_width, picture_height, cfg->isEncode);

    if (cfg->isEncode) {
        return nvenc_dispatch_create_context(drv, cfg, picture_width, picture_height, context);
    }

    //find the codec they've selected
    const NVCodec *selectedCodec = NULL;
    for (const NVCodec *c = __start_nvd_codecs; c < __stop_nvd_codecs; c++) {
        for (int i = 0; i < c->supportedProfileCount; i++) {
            if (c->supportedProfiles[i] == cfg->profile) {
                selectedCodec = c;
                break;
            }
        }
    }
    if (selectedCodec == NULL) {
        LOG("Unable to find codec for profile: %d", cfg->profile);
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    if (num_render_targets) {
        // Update the decoder configuration to match the passed in surfaces.
        NVSurface *surface = (NVSurface *) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, render_targets[0]);
        if (!surface) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        cfg->surfaceFormat = surface->format;
        cfg->chromaFormat = surface->chromaFormat;
        cfg->bitDepth = surface->bitDepth;
    }

     // Setting to maximun value if num_render_targets == 0 to prevent picture index overflow as additional surfaces can be created after calling nvCreateContext
    int surfaceCount = num_render_targets > 0 ? num_render_targets : 32;

    if (surfaceCount > 32) {
        LOG("Application requested %d surface(s), limiting to 32. This may cause issues.", surfaceCount);
        surfaceCount = 32;
    }

    int display_area_width = picture_width;
    int display_area_height = picture_height;

    // If we're increasing the surface size for the chroma subsampling,
    // increase the displayArea to match
    switch(cfg->chromaFormat) {
        case cudaVideoChromaFormat_422:
            display_area_width = ROUND_UP(display_area_width, 2);
            break;
        case cudaVideoChromaFormat_420:
            display_area_width = ROUND_UP(display_area_width, 2);
            display_area_height = ROUND_UP(display_area_height, 2);
            break;
        default:
            // no change needed
            break;
    }

    CUVIDDECODECREATEINFO vdci = {
        .CodecType           = cfg->cudaCodec,
        .ulCreationFlags     = cudaVideoCreate_PreferCUVID,
        .ulIntraDecodeOnly   = 0, //TODO (flag & VA_PROGRESSIVE) != 0
        .display_area.right  = display_area_width,
        .display_area.bottom = display_area_height,
        .ChromaFormat        = cfg->chromaFormat,
        .OutputFormat        = cfg->surfaceFormat,
        .bitDepthMinus8      = cfg->bitDepth - 8,
        .DeinterlaceMode     = cudaVideoDeinterlaceMode_Weave,

        //we only ever map one frame at a time, so we can set this to 1
        //it isn't particually efficient to do this, but it is simple
        .ulNumOutputSurfaces = 1,
        //just allocate as many surfaces as have been created since we can never have as much information as the decode to guess correctly
        .ulNumDecodeSurfaces = surfaceCount,
        //.vidLock             = drv->vidLock
    };
    vdci.ulWidth = vdci.ulMaxWidth = vdci.ulTargetWidth = picture_width;
    vdci.ulHeight = vdci.ulMaxHeight = vdci.ulTargetHeight = picture_height;

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    CUvideodecoder decoder;
    CHECK_CUDA_RESULT_RETURN(cv->cuvidCreateDecoder(&decoder, &vdci), VA_STATUS_ERROR_ALLOCATION_FAILED);
    nvStatsIncrement(drv, NV_STAT_DECODER_CREATES);

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    Object contextObj = nvAllocateObject(drv, OBJECT_TYPE_CONTEXT, sizeof(NVContext));
    LOG("Creating decoder: %p for context id: %d", decoder, contextObj->id);

    NVContext *nvCtx = (NVContext*) contextObj->obj;
    nvCtx->drv = drv;
    nvCtx->decoder = decoder;
    nvCtx->profile = cfg->profile;
    nvCtx->entrypoint = cfg->entrypoint;
    nvCtx->width = picture_width;
    nvCtx->height = picture_height;
    nvCtx->codec = selectedCodec;
    nvCtx->cudaCodec = cfg->cudaCodec;
    nvCtx->decoderSurfaceFormat = cfg->surfaceFormat;
    nvCtx->decoderChromaFormat = cfg->chromaFormat;
    nvCtx->decoderBitDepth = cfg->bitDepth;
    nvCtx->surfaceCount = surfaceCount;

    pthread_mutexattr_t attrib;
    pthread_mutexattr_init(&attrib);
    pthread_mutexattr_settype(&attrib, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&nvCtx->surfaceCreationMutex, &attrib);
    pthread_mutexattr_destroy(&attrib);

    pthread_mutex_init(&nvCtx->resolveMutex, NULL);
    pthread_cond_init(&nvCtx->resolveCondition, NULL);
    pthread_cond_init(&nvCtx->videoProcCondition, NULL);
    int err = pthread_create(&nvCtx->resolveThread, NULL, &resolveSurfaces, nvCtx);
    if (err != 0) {
        LOG("Unable to create resolve thread: %d", err);
        deleteObject(drv, contextObj->id);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    nvCtx->resolveThreadStarted = true;

    *context = contextObj->id;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvDestroyContext(
        VADriverContextP ctx,
        VAContextID context)
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    LOG("Destroying context: %d", context);

    // The lock is held across the whole teardown, for both entrypoints. A
    // decode context used to drop it before destroyContext(), which left a
    // window in which a concurrent nvBeginPicture()/nvRenderPicture() could
    // look the context up and start using it while destroyContext() was freeing
    // codecData, bitstreamBuffer and sliceOffsets underneath it. The resolve
    // thread takes resolveMutex but never objectCreationMutex, so joining it
    // with the lock held cannot deadlock.
    pthread_mutex_lock(&drv->objectCreationMutex);
    NVContext *nvCtx = (NVContext*) nvGetObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);

    if (nvCtx == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    if (nvCtx->entrypoint != VAEntrypointVideoProc) {
        finishDecodeCalls(drv, nvCtx);
        if (!destroyContext(nvCtx)) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        // The resolver has joined, so nothing can be mid-resolve on these
        // surfaces any more; release anyone still waiting on them.
        finishContextSurfacesLocked(drv, context);
        deleteObject(drv, context);
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_SUCCESS;
    }

    if (nvCtx->videoProcDestroying) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    finishVideoProcCalls(drv, nvCtx, context);
    if (!destroyContext(nvCtx)) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    /* Surfaces keep a raw back-pointer to the context they were last used on,
     * and VA-API does not require a client to destroy its surfaces before the
     * context. Anything that later reads surface->context — nvSyncSurface
     * checking isEncode, nvGetImage, the VideoProc blit —
     * would be dereferencing freed memory. Clear the back-pointers here so
     * "context is gone" is representable as NULL rather than as a dangling
     * pointer whose behaviour depends on whether the allocator has reused the
     * block yet. */
    pthread_mutex_lock(&drv->objectCreationMutex);
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->type == OBJECT_TYPE_SURFACE && o->obj != NULL) {
            NVSurface *surface = (NVSurface*) o->obj;
            if (surface->context == nvCtx) {
                /* destroyContext() has already joined the resolve thread, so
                 * any surface still queued for it will never be resolved.
                 * Release the flag and wake anyone blocked in
                 * waitSurfaceResolved(), otherwise a later vaSyncSurface or
                 * vaExportSurfaceHandle on this surface blocks forever. */
                setSurfaceResolving(surface, false);
                surface->context = NULL;
                surface->pictureIdx = -1;
            }
        }
    END_FOR_EACH
    pthread_mutex_unlock(&drv->objectCreationMutex);

    deleteObject(drv, context);
    pthread_mutex_unlock(&drv->objectCreationMutex);

    return VA_STATUS_SUCCESS;
}

// Requires drv->objectCreationMutex. Hands the surface's picture index back to
// the context that assigned it. That isn't necessarily the surface's current
// context: a VideoProc blit into the surface moves contextId/context without
// touching the index, so scan every context instead.
static void releasePictureIdxLocked(NVDriver *drv, NVSurface *surface) {
    if (surface == NULL || surface->pictureIdx < 0) {
        return;
    }
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->type == OBJECT_TYPE_CONTEXT) {
            NVContext *nvCtx = (NVContext*) o->obj;
            if (nvCtx != NULL && surface->pictureIdx < 32 &&
                nvCtx->pictureIdxOwners[surface->pictureIdx] == surface) {
                nvCtx->pictureIdxOwners[surface->pictureIdx] = NULL;
            }
        }
    END_FOR_EACH
    surface->pictureIdx = -1;
}

static bool isSurfaceResolving(NVSurface *surface) {
    pthread_mutex_lock(&surface->mutex);
    bool resolving = surface->resolving != 0;
    pthread_mutex_unlock(&surface->mutex);
    return resolving;
}

// Requires drv->objectCreationMutex. Gives the surface a picture index on nvCtx:
// a free one if there is one, otherwise the one held longest without being
// decoded into or referenced. VA-API doesn't say which surfaces a client still
// needs, so the least recently used index is the one least likely to be
// referenced again. A surface whose resolve is still pending keeps its index,
// since the resolve thread maps the frame through it.
static bool acquirePictureIdxLocked(NVDriver *drv, NVContext *nvCtx, NVSurface *surface) {
    const int limit = nvCtx->surfaceCount < 32 ? nvCtx->surfaceCount : 32;
    int idx = -1;
    NVSurface *victim = NULL;
    for (int i = 0; i < limit; i++) {
        NVSurface *holder = nvCtx->pictureIdxOwners[i];
        if (holder == NULL) {
            idx = i;
            victim = NULL;
            break;
        }
        if ((victim == NULL || holder->pictureIdxLastUsed < victim->pictureIdxLastUsed) &&
            !isSurfaceResolving(holder)) {
            idx = i;
            victim = holder;
        }
    }
    if (idx < 0) {
        return false;
    }
    if (victim != NULL) {
        LOG_DEBUG("Reassigning picture index %d from surface %p to %p", idx, victim, surface);
        victim->pictureIdx = -1;
    }
    nvCtx->pictureIdxOwners[idx] = surface;
    nvCtx->pictureIdxAssigned = true;
    surface->pictureIdx = idx;
    touchPictureIdx(drv, surface);
    return true;
}

static VAStatus recreateDecoderForSurface(NVContext *nvCtx, NVSurface *surface) {
    if (nvCtx->decoderSurfaceFormat == surface->format &&
        nvCtx->decoderChromaFormat == surface->chromaFormat &&
        nvCtx->decoderBitDepth == surface->bitDepth) {
        return VA_STATUS_SUCCESS;
    }

    if (nvCtx->pictureIdxAssigned) {
        LOG("Decoder/surface format mismatch after decode start: decoder format=%d chroma=%d bitDepth=%d, surface format=%d chroma=%d bitDepth=%d",
            nvCtx->decoderSurfaceFormat, nvCtx->decoderChromaFormat, nvCtx->decoderBitDepth,
            surface->format, surface->chromaFormat, surface->bitDepth);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    int display_area_width = nvCtx->width;
    int display_area_height = nvCtx->height;

    switch(surface->chromaFormat) {
        case cudaVideoChromaFormat_422:
            display_area_width = ROUND_UP(display_area_width, 2);
            break;
        case cudaVideoChromaFormat_420:
            display_area_width = ROUND_UP(display_area_width, 2);
            display_area_height = ROUND_UP(display_area_height, 2);
            break;
        default:
            break;
    }

    CUVIDDECODECREATEINFO vdci = {
        .CodecType           = nvCtx->cudaCodec,
        .ulCreationFlags     = cudaVideoCreate_PreferCUVID,
        .ulIntraDecodeOnly   = 0,
        .display_area.right  = display_area_width,
        .display_area.bottom = display_area_height,
        .ChromaFormat        = surface->chromaFormat,
        .OutputFormat        = surface->format,
        .bitDepthMinus8      = surface->bitDepth - 8,
        .DeinterlaceMode     = cudaVideoDeinterlaceMode_Weave,
        .ulNumOutputSurfaces = 1,
        .ulNumDecodeSurfaces = nvCtx->surfaceCount,
    };
    vdci.ulWidth = vdci.ulMaxWidth = vdci.ulTargetWidth = nvCtx->width;
    vdci.ulHeight = vdci.ulMaxHeight = vdci.ulTargetHeight = nvCtx->height;

    NVDriver *drv = nvCtx->drv;
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
    if (nvCtx->decoder != NULL) {
        CHECK_CUDA_RESULT(cv->cuvidDestroyDecoder(nvCtx->decoder));
        nvCtx->decoder = NULL;
    }

    CUvideodecoder decoder;
    CUresult result = cv->cuvidCreateDecoder(&decoder, &vdci);
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
    if (result != CUDA_SUCCESS) {
        LOG("cuvidCreateDecoder failed while matching first surface: %d", result);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    nvCtx->decoder = decoder;
    nvCtx->decoderSurfaceFormat = surface->format;
    nvCtx->decoderChromaFormat = surface->chromaFormat;
    nvCtx->decoderBitDepth = surface->bitDepth;
    //a new decoder starts out with the context-sized display area
    nvCtx->appliedDisplayWidth = 0;
    nvCtx->appliedDisplayHeight = 0;
    nvCtx->decoderHasDecoded = false;
    nvStatsIncrement(drv, NV_STAT_DECODER_CREATES);
    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateBuffer(
        VADriverContextP ctx,
        VAContextID context,		/* in */
        VABufferType type,		/* in */
        unsigned int size,		/* in */
        unsigned int num_elements,	/* in */
        void *data,			/* in */
        VABufferID *buf_id
    )
{
    //LOG("got buffer %p, type %x, size %u, elements %u", data, type, size, num_elements);
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    NVContext *nvCtx = (NVContext*) nvGetObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);
    if (nvCtx == NULL) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    /* Coded buffer for encoding: allocate NVCodedBuffer */
    if (type == VAEncCodedBufferType) {
        NVCodedBuffer *coded = (NVCodedBuffer*) calloc(1, sizeof(NVCodedBuffer));
        if (coded == NULL) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }

        /* Pre-allocate the bitstream storage */
        coded->bitstreamAlloc = size; /* size requested by app is the max coded size */
        coded->bitstreamData = malloc(size);
        if (coded->bitstreamData == NULL) {
            free(coded);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        coded->hasData = false;

        Object bufferObject = nvAllocateObject(drv, OBJECT_TYPE_BUFFER, sizeof(NVBuffer));
        *buf_id = bufferObject->id;

        NVBuffer *buf = (NVBuffer*) bufferObject->obj;
        buf->bufferType = type;
        buf->elements = 1;
        buf->size = sizeof(NVCodedBuffer);
        buf->ptr = coded;
        buf->offset = 0;

        return VA_STATUS_SUCCESS;
    }

    //TODO should pool these as most of the time these should be the same size
    Object bufferObject = nvAllocateObject(drv, OBJECT_TYPE_BUFFER, sizeof(NVBuffer));
    *buf_id = bufferObject->id;

    NVBuffer *buf = (NVBuffer*) bufferObject->obj;
    buf->bufferType = type;
    buf->elements = num_elements;
    buf->size = num_elements * size;
    // NB: the buffer always starts at the client's data. This used to walk
    // backwards from the client's pointer to recover the VP8 frame header that
    // lives in front of the slice data, which read unrelated memory and made
    // NVDEC decode every VP8 frame to a single constant image.
    buf->ptr = memalign(16, buf->size);
    buf->offset = 0;

    if (buf->ptr == NULL) {
        LOG("Unable to allocate buffer of %zu bytes", buf->size);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    if (data != NULL)
    {
        memcpy(buf->ptr, data, buf->size);
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvBufferSetNumElements(
        VADriverContextP ctx,
        VABufferID buf_id,	/* in */
        unsigned int num_elements	/* in */
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvMapBuffer(
        VADriverContextP ctx,
        VABufferID buf_id,	/* in */
        void **pbuf         /* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVBuffer *buf = nvGetObjectPtr(drv, OBJECT_TYPE_BUFFER, buf_id);

    if (buf == NULL || buf->ptr == NULL) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    /* Coded buffer: return pointer to VACodedBufferSegment */
    if (buf->bufferType == VAEncCodedBufferType) {
        NVCodedBuffer *coded = (NVCodedBuffer*) buf->ptr;
        if (coded->hasData) {
            coded->segment.size = coded->bitstreamSize;
            coded->segment.bit_offset = 0;
            coded->segment.status = 0;
            coded->segment.reserved = 0;
            coded->segment.buf = coded->bitstreamData;
            coded->segment.next = NULL;
            *pbuf = &coded->segment;
        } else {
            /* No data yet — return empty segment */
            coded->segment.size = 0;
            coded->segment.bit_offset = 0;
            coded->segment.status = 0;
            coded->segment.reserved = 0;
            coded->segment.buf = NULL;
            coded->segment.next = NULL;
            *pbuf = &coded->segment;
        }
        return VA_STATUS_SUCCESS;
    }

    *pbuf = buf->ptr;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvUnmapBuffer(
        VADriverContextP ctx,
        VABufferID buf_id	/* in */
    )
{
    return VA_STATUS_SUCCESS;
}

static VAStatus nvDestroyBuffer(
        VADriverContextP ctx,
        VABufferID buffer_id
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVBuffer *buf = nvGetObjectPtr(drv, OBJECT_TYPE_BUFFER, buffer_id);

    if (buf == NULL) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    if (buf->ptr != NULL) {
        /* Free coded buffer internals before freeing the NVCodedBuffer itself */
        if (buf->bufferType == VAEncCodedBufferType) {
            NVCodedBuffer *coded = (NVCodedBuffer*) buf->ptr;
            free(coded->bitstreamData);
            coded->bitstreamData = NULL;
        }
        free(buf->ptr);
    }

    deleteObject(drv, buffer_id);

    return VA_STATUS_SUCCESS;
}

static uint8_t clampU8(int value) {
    if (value < 0) {
        return 0;
    }
    if (value > 255) {
        return 255;
    }
    return (uint8_t) value;
}

typedef struct {
    int vToR;
    int uToG;
    int vToG;
    int uToB;
} ColorMatrix;

typedef struct {
    int sampleShift;
    int yScale;
    int yOffset;
    int uvOffset;
    int rounding;
    int valueShift;
} VideoProcSampleInfo;

static const ColorMatrix kLimitedRangeColorMatrices[] = {
    { 409, 100, 208, 516 },
    { 459,  55, 136, 541 },
    { 430,  48, 167, 548 },
};

static const ColorMatrix kFullRangeColorMatrices[] = {
    { 359,  88, 183, 454 },
    { 403,  48, 120, 475 },
    { 377,  42, 146, 482 },
};

static const char *colorMatrixName(const ColorMatrix *matrix) {
    if (matrix == &kLimitedRangeColorMatrices[0] || matrix == &kFullRangeColorMatrices[0]) {
        return "BT.601";
    }
    if (matrix == &kLimitedRangeColorMatrices[1] || matrix == &kFullRangeColorMatrices[1]) {
        return "BT.709";
    }
    if (matrix == &kLimitedRangeColorMatrices[2] || matrix == &kFullRangeColorMatrices[2]) {
        return "BT.2020";
    }
    return "unknown";
}

static const char *sourceRangeName(uint8_t range) {
    switch (range) {
    case VA_SOURCE_RANGE_FULL:
        return "full";
    case VA_SOURCE_RANGE_REDUCED:
        return "limited";
    case VA_SOURCE_RANGE_UNKNOWN:
    default:
        return "unknown";
    }
}

static const char *effectiveRangeName(bool fullRange) {
    return fullRange ? "full" : "limited";
}

VAProcColorStandardType nvColorStandardFromMatrixCoefficients(uint8_t matrixCoefficients) {
    switch (matrixCoefficients) {
    case 1:
        return VAProcColorStandardBT709;
    case 4:
        return VAProcColorStandardBT470M;
    case 5:
        return VAProcColorStandardBT470BG;
    case 6:
        return VAProcColorStandardSMPTE170M;
    case 7:
        return VAProcColorStandardSMPTE240M;
    case 9:
        return VAProcColorStandardBT2020;
    default:
        return VAProcColorStandardNone;
    }
}

void nvSurfaceResetColorMetadata(NVSurface *surface) {
    if (surface == NULL) {
        return;
    }

    surface->colorStandard = VAProcColorStandardNone;
    surface->colorRangeFull = false;
}

void nvSurfaceSetColorMetadata(NVSurface *surface, VAProcColorStandardType colorStandard, bool colorRangeFull) {
    if (surface == NULL) {
        return;
    }

    surface->colorStandard = colorStandard;
    surface->colorRangeFull = colorRangeFull;
}

void nvSurfaceCopyColorMetadata(NVSurface *dst, const NVSurface *src) {
    if (dst == NULL || src == NULL) {
        return;
    }

    dst->colorStandard = src->colorStandard;
    dst->colorRangeFull = src->colorRangeFull;
}

static BackingImage *metadataBackingImage(BackingImage *img) {
    if (img != NULL && img->borrowedBackingImage != NULL) {
        return img->borrowedBackingImage;
    }
    return img;
}

static const BackingImage *constMetadataBackingImage(const BackingImage *img) {
    if (img != NULL && img->borrowedBackingImage != NULL) {
        return img->borrowedBackingImage;
    }
    return img;
}

void nvSurfaceCopyColorMetadataFromBackingImage(NVSurface *surface, const BackingImage *img) {
    const BackingImage *metadataImg = constMetadataBackingImage(img);
    if (surface == NULL || metadataImg == NULL) {
        return;
    }

    surface->colorStandard = metadataImg->colorStandard;
    surface->colorRangeFull = metadataImg->colorRangeFull;
}

void nvBackingImageStoreSurfaceColorMetadata(BackingImage *img, const NVSurface *surface) {
    BackingImage *metadataImg = metadataBackingImage(img);
    if (metadataImg == NULL || surface == NULL) {
        return;
    }

    metadataImg->colorStandard = surface->colorStandard;
    metadataImg->colorRangeFull = surface->colorRangeFull;
}

void nvBackingImageCopyColorMetadata(BackingImage *dst, const BackingImage *src) {
    const BackingImage *metadataSrc = constMetadataBackingImage(src);
    if (dst == NULL || metadataSrc == NULL) {
        return;
    }

    dst->colorStandard = metadataSrc->colorStandard;
    dst->colorRangeFull = metadataSrc->colorRangeFull;
}

const char *nvColorStandardName(VAProcColorStandardType colorStandard) {
    switch (colorStandard) {
    case VAProcColorStandardNone:
        return "None";
    case VAProcColorStandardBT601:
        return "BT.601";
    case VAProcColorStandardBT709:
        return "BT.709";
    case VAProcColorStandardBT470M:
        return "BT.470M";
    case VAProcColorStandardBT470BG:
        return "BT.470BG";
    case VAProcColorStandardSMPTE170M:
        return "SMPTE170M";
    case VAProcColorStandardSMPTE240M:
        return "SMPTE240M";
    case VAProcColorStandardGenericFilm:
        return "GenericFilm";
    case VAProcColorStandardSRGB:
        return "sRGB";
    case VAProcColorStandardSTRGB:
        return "stRGB";
    case VAProcColorStandardXVYCC601:
        return "xvYCC601";
    case VAProcColorStandardXVYCC709:
        return "xvYCC709";
    case VAProcColorStandardBT2020:
        return "BT.2020";
    case VAProcColorStandardExplicit:
        return "Explicit";
    default:
        return "unknown";
    }
}

static const ColorMatrix *colorMatrixForStandard(VAProcColorStandardType colorStandard, uint32_t width, bool fullRange) {
    const ColorMatrix *matrices = fullRange ? kFullRangeColorMatrices : kLimitedRangeColorMatrices;

    switch (colorStandard) {
    case VAProcColorStandardBT601:
    case VAProcColorStandardSMPTE170M:
    case VAProcColorStandardBT470M:
    case VAProcColorStandardBT470BG:
        return &matrices[0];
    case VAProcColorStandardBT709:
    case VAProcColorStandardSMPTE240M:
        return &matrices[1];
    case VAProcColorStandardBT2020:
        return &matrices[2];
    case VAProcColorStandardNone:
    default:
        return width >= 1280 ? &matrices[1] : &matrices[0];
    }
}

static VAProcColorStandardType effectiveSurfaceColorStandard(const NVSurface *src, const VAProcPipelineParameterBuffer *pipeline) {
    if (pipeline->surface_color_standard == VAProcColorStandardExplicit) {
        return nvColorStandardFromMatrixCoefficients(pipeline->input_color_properties.matrix_coefficients);
    }
    if (pipeline->surface_color_standard != VAProcColorStandardNone) {
        return pipeline->surface_color_standard;
    }
    if (src != NULL && src->colorStandard != VAProcColorStandardNone) {
        return src->colorStandard;
    }
    return VAProcColorStandardNone;
}

static bool effectiveSurfaceColorRangeFull(const NVSurface *src, const VAProcPipelineParameterBuffer *pipeline) {
    if (pipeline->input_color_properties.color_range == VA_SOURCE_RANGE_FULL) {
        return true;
    }
    if (pipeline->input_color_properties.color_range == VA_SOURCE_RANGE_REDUCED) {
        return false;
    }
    return src != NULL && src->colorRangeFull;
}

static VideoProcSampleInfo videoProcSampleInfoForFormat(NVFormat format, bool fullRange) {
    const int yScale = fullRange ? 256 : 298;
    switch (format) {
    case NV_FORMAT_P010:
        return (VideoProcSampleInfo) { 6, yScale, fullRange ? 0 : 64, 512, 512, 10 };
    case NV_FORMAT_P012:
        return (VideoProcSampleInfo) { 4, yScale, fullRange ? 0 : 256, 2048, 2048, 12 };
    case NV_FORMAT_NV12:
    default:
        return (VideoProcSampleInfo) { 0, yScale, fullRange ? 0 : 16, 128, 128, 8 };
    }
}

static bool loadVideoProcKernel(NVDriver *drv, bool is16Bit) {
    if (is16Bit) {
        static bool loggedP010KernelFailure = false;

        if (drv->p010ToArgbKernel != NULL) {
            return true;
        }
        if (drv->videoProcKernelP010Failed) {
            return false;
        }

        if (CHECK_CUDA_RESULT(drv->cu->cuModuleLoadData(&drv->videoProcModuleP010, p010ToArgbPtx)) ||
            CHECK_CUDA_RESULT(drv->cu->cuModuleGetFunction(&drv->p010ToArgbKernel, drv->videoProcModuleP010, "p010_to_argb"))) {
            if (drv->videoProcModuleP010 != NULL) {
                CHECK_CUDA_RESULT(drv->cu->cuModuleUnload(drv->videoProcModuleP010));
                drv->videoProcModuleP010 = NULL;
            }
            drv->p010ToArgbKernel = NULL;
            drv->videoProcKernelP010Failed = true;
            if (!loggedP010KernelFailure) {
                LOG("CUDA P010 VideoProc kernel unavailable, using CPU fallback");
                loggedP010KernelFailure = true;
            }
            return false;
        }

        return true;
    } else {
        static bool loggedNV12KernelFailure = false;

        if (drv->nv12ToArgbKernel != NULL) {
            return true;
        }
        if (drv->videoProcKernelFailed) {
            return false;
        }

        if (CHECK_CUDA_RESULT(drv->cu->cuModuleLoadData(&drv->videoProcModule, nv12ToArgbPtx)) ||
            CHECK_CUDA_RESULT(drv->cu->cuModuleGetFunction(&drv->nv12ToArgbKernel, drv->videoProcModule, "nv12_to_argb"))) {
            if (drv->videoProcModule != NULL) {
                CHECK_CUDA_RESULT(drv->cu->cuModuleUnload(drv->videoProcModule));
                drv->videoProcModule = NULL;
            }
            drv->nv12ToArgbKernel = NULL;
            drv->videoProcKernelFailed = true;
            if (!loggedNV12KernelFailure) {
                LOG("CUDA NV12 VideoProc kernel unavailable, using CPU fallback");
                loggedNV12KernelFailure = true;
            }
            return false;
        }

        return true;
    }
}

static uint32_t rgbOrderForFourcc(uint32_t fourcc) {
    switch (fourcc) {
    case VA_FOURCC_RGBA:
    case VA_FOURCC_RGBX:
        return 1;
    case VA_FOURCC_ARGB:
    case VA_FOURCC_XRGB:
        return 2;
    case VA_FOURCC_ABGR:
    case VA_FOURCC_XBGR:
        return 3;
    case VA_FOURCC_BGRA:
    case VA_FOURCC_BGRX:
    default:
        return 0;
    }
}

static size_t roundVideoProcBufferSize(size_t requiredSize) {
    const size_t blockSize = 1024 * 1024;
    if (requiredSize > SIZE_MAX - (blockSize - 1)) {
        return requiredSize;
    }
    return (requiredSize + blockSize - 1) & ~(blockSize - 1);
}

static bool ensureVideoProcBuffer(NVDriver *drv, CUdeviceptr *buffer, size_t *bufferSize, size_t requiredSize) {
    if (*bufferSize >= requiredSize && *buffer != 0) {
        return true;
    }
    if (*buffer != 0 && CHECK_CUDA_RESULT(drv->cu->cuMemFree(*buffer))) {
        *buffer = 0;
        *bufferSize = 0;
        return false;
    }
    *buffer = 0;
    *bufferSize = 0;
    const size_t allocSize = roundVideoProcBufferSize(requiredSize);
    if (CHECK_CUDA_RESULT(drv->cu->cuMemAlloc(buffer, allocSize))) {
        return false;
    }
    *bufferSize = allocSize;
    return true;
}

static bool ensureCpuVideoProcBuffer(void **buffer, size_t *bufferSize, size_t requiredSize) {
    if (*bufferSize >= requiredSize && *buffer != NULL) {
        return true;
    }

    const size_t allocSize = roundVideoProcBufferSize(requiredSize);
    void *newBuffer = realloc(*buffer, allocSize);
    if (newBuffer == NULL) {
        return false;
    }

    *buffer = newBuffer;
    *bufferSize = allocSize;
    return true;
}

static void writeRgbPixel(uint8_t *dst, uint32_t fourcc, uint8_t r, uint8_t g, uint8_t b) {
    switch (fourcc) {
    case VA_FOURCC_RGBA:
    case VA_FOURCC_RGBX:
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = 255;
        break;
    case VA_FOURCC_BGRA:
    case VA_FOURCC_BGRX:
        dst[0] = b;
        dst[1] = g;
        dst[2] = r;
        dst[3] = 255;
        break;
    case VA_FOURCC_ARGB:
    case VA_FOURCC_XRGB:
        dst[0] = 255;
        dst[1] = r;
        dst[2] = g;
        dst[3] = b;
        break;
    case VA_FOURCC_ABGR:
    case VA_FOURCC_XBGR:
        dst[0] = 255;
        dst[1] = b;
        dst[2] = g;
        dst[3] = r;
        break;
    default:
        dst[0] = b;
        dst[1] = g;
        dst[2] = r;
        dst[3] = 255;
        break;
    }
}

static bool convertNV12ToARGBCuda(NVDriver *drv, BackingImage *srcImg, BackingImage *dstImg, uint32_t width, uint32_t height, bool is16Bit, const ColorMatrix *matrix, VideoProcSampleInfo sampleInfo) {
    if (srcImg->arrays[0] == NULL || srcImg->arrays[1] == NULL) {
        return false;
    }

    const size_t bpp = is16Bit ? 2 : 1;
    const size_t ySize = (size_t) width * height * bpp;
    const size_t uvHeight = (height + 1) / 2;
    const size_t uvSize = (size_t) width * uvHeight * bpp;
    const size_t argbSize = (size_t) width * height * 4;
    CUdeviceptr dstDevice = dstImg->externalDevicePtr != 0 ? dstImg->externalDevicePtr + (CUdeviceptr) dstImg->offsets[0] : drv->videoProcArgbBuffer;
    uint32_t dstPitch = dstImg->externalDevicePtr != 0 ? (uint32_t) dstImg->strides[0] : width * 4;

    pthread_mutex_lock(&drv->exportMutex);
    if (!loadVideoProcKernel(drv, is16Bit) ||
        !ensureVideoProcBuffer(drv, &drv->videoProcYBuffer, &drv->videoProcYBufferSize, ySize) ||
        !ensureVideoProcBuffer(drv, &drv->videoProcUVBuffer, &drv->videoProcUVBufferSize, uvSize)) {
        goto fail;
    }
    if (dstImg->externalDevicePtr == 0 &&
        !ensureVideoProcBuffer(drv, &drv->videoProcArgbBuffer, &drv->videoProcArgbBufferSize, argbSize)) {
        goto fail;
    }
    if (dstImg->externalDevicePtr == 0) {
        dstDevice = drv->videoProcArgbBuffer;
    }

    CUDA_MEMCPY2D yCpy = {
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = srcImg->arrays[0],
        .dstMemoryType = CU_MEMORYTYPE_DEVICE,
        .dstDevice = drv->videoProcYBuffer,
        .dstPitch = width * bpp,
        .WidthInBytes = width * bpp,
        .Height = height
    };
    CUDA_MEMCPY2D uvCpy = {
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = srcImg->arrays[1],
        .dstMemoryType = CU_MEMORYTYPE_DEVICE,
        .dstDevice = drv->videoProcUVBuffer,
        .dstPitch = width * bpp,
        .WidthInBytes = width * bpp,
        .Height = uvHeight
    };
    // Queue the two input copies async on stream 0; the kernel below runs on
    // the same stream so it observes them in order, and the frame is fully
    // synchronised before we signal completion (cuStreamSynchronize for an
    // external dst, or the synchronous ARGB copy-back otherwise). This drops two
    // host-side blocking waits per converted frame.
    if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2DAsync(&yCpy, 0)) ||
        CHECK_CUDA_RESULT(drv->cu->cuMemcpy2DAsync(&uvCpy, 0))) {
        goto fail;
    }

    uint32_t yPitch = width * bpp;
    uint32_t uvPitch = width * bpp;
    uint32_t order = rgbOrderForFourcc((uint32_t) dstImg->fourcc);
    uint32_t vToR = (uint32_t) matrix->vToR;
    uint32_t uToG = (uint32_t) matrix->uToG;
    uint32_t vToG = (uint32_t) matrix->vToG;
    uint32_t uToB = (uint32_t) matrix->uToB;
    uint32_t yScale = (uint32_t) sampleInfo.yScale;
    uint32_t sampleShift = (uint32_t) sampleInfo.sampleShift;
    uint32_t yOffset = (uint32_t) sampleInfo.yOffset;
    uint32_t uvOffset = (uint32_t) sampleInfo.uvOffset;
    uint32_t rounding = (uint32_t) sampleInfo.rounding;
    uint32_t valueShift = (uint32_t) sampleInfo.valueShift;
    void *nv12Args[] = {
        &drv->videoProcYBuffer,
        &drv->videoProcUVBuffer,
        &dstDevice,
        &width,
        &height,
        &yPitch,
        &uvPitch,
        &dstPitch,
        &order,
        &vToR,
        &uToG,
        &vToG,
        &uToB,
        &yScale,
        &yOffset,
        &uvOffset,
        &rounding,
        &valueShift
    };
    void *p010Args[] = {
        &drv->videoProcYBuffer,
        &drv->videoProcUVBuffer,
        &dstDevice,
        &width,
        &height,
        &yPitch,
        &uvPitch,
        &dstPitch,
        &order,
        &vToR,
        &uToG,
        &vToG,
        &uToB,
        &yScale,
        &sampleShift,
        &yOffset,
        &uvOffset,
        &rounding,
        &valueShift
    };
    void **args = is16Bit ? p010Args : nv12Args;
    CUfunction kernel = is16Bit ? drv->p010ToArgbKernel : drv->nv12ToArgbKernel;
    if (CHECK_CUDA_RESULT(drv->cu->cuLaunchKernel(kernel,
            (width + 15) / 16, (height + 15) / 16, 1,
            16, 16, 1, 0, 0, args, NULL))) {
        goto fail;
    }

    if (dstImg->externalDevicePtr == 0) {
        CUDA_MEMCPY2D argbCpy = {
            .srcMemoryType = CU_MEMORYTYPE_DEVICE,
            .srcDevice = drv->videoProcArgbBuffer,
            .srcPitch = width * 4,
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = dstImg->arrays[0],
            .WidthInBytes = width * 4,
            .Height = height
        };
        if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&argbCpy))) {
            goto fail;
        }
    } else if (CHECK_CUDA_RESULT(drv->cu->cuStreamSynchronize(0))) {
        goto fail;
    }

    pthread_mutex_unlock(&drv->exportMutex);
    return true;

fail:
    pthread_mutex_unlock(&drv->exportMutex);
    return false;
}

static bool convertNV12ToARGB(NVDriver *drv, BackingImage *srcImg, BackingImage *dstImg, uint32_t width, uint32_t height, const ColorMatrix *matrix, VideoProcSampleInfo sampleInfo) {
    const bool is16Bit = srcImg->format == NV_FORMAT_P010 || srcImg->format == NV_FORMAT_P012;
    const char *formatName = is16Bit ? "P010/P012" : "NV12";

    if (dstImg->externalMapping == NULL || dstImg->externalDevicePtr != 0) {
        if (convertNV12ToARGBCuda(drv, srcImg, dstImg, width, height, is16Bit, matrix, sampleInfo)) {
            nvStatsIncrement(drv, NV_STAT_VIDEOPROC_CUDA);
            static bool loggedCudaVideoProc[2] = { false, false };
            const int logIndex = is16Bit ? 1 : 0;
            if (!loggedCudaVideoProc[logIndex]) {
                LOG("Using CUDA %s to RGB VideoProc conversion", formatName);
                loggedCudaVideoProc[logIndex] = true;
            }
            return true;
        }
        nvStatsIncrement(drv, NV_STAT_VIDEOPROC_CUDA_FAILURES);
        static bool loggedCudaFallback[2] = { false, false };
        const int logIndex = is16Bit ? 1 : 0;
        if (!loggedCudaFallback[logIndex]) {
            LOG("CUDA %s to RGB conversion failed, falling back to CPU", formatName);
            loggedCudaFallback[logIndex] = true;
        }
    }
    nvStatsIncrement(drv, NV_STAT_VIDEOPROC_CPU_FALLBACK);

    const size_t bpp = is16Bit ? 2 : 1;
    const size_t ySize = (size_t) width * height * bpp;
    const size_t uvSize = (size_t) width * ((height + 1) / 2) * bpp;
    const size_t argbSize = (size_t) width * height * 4;

    pthread_mutex_lock(&drv->exportMutex);

    if (!ensureCpuVideoProcBuffer(&drv->cpuVideoProcYBuffer, &drv->cpuVideoProcYBufferSize, ySize) ||
        !ensureCpuVideoProcBuffer(&drv->cpuVideoProcUVBuffer, &drv->cpuVideoProcUVBufferSize, uvSize)) {
        goto fail;
    }
    if (dstImg->externalMapping == NULL &&
        !ensureCpuVideoProcBuffer(&drv->cpuVideoProcArgbBuffer, &drv->cpuVideoProcArgbBufferSize, argbSize)) {
        goto fail;
    }

    uint8_t *yPlane = drv->cpuVideoProcYBuffer;
    uint8_t *uvPlane = drv->cpuVideoProcUVBuffer;
    uint8_t *argb = dstImg->externalMapping == NULL ? drv->cpuVideoProcArgbBuffer : NULL;

    if (srcImg->externalMapping != NULL) {
        const uint8_t *srcY = (const uint8_t*) srcImg->externalMapping + srcImg->offsets[0];
        const uint8_t *srcUV = (const uint8_t*) srcImg->externalMapping + srcImg->offsets[1];
        for (uint32_t y = 0; y < height; y++) {
            memcpy(yPlane + (size_t) y * width * bpp, srcY + (size_t) y * srcImg->strides[0], width * bpp);
        }
        for (uint32_t y = 0; y < (height + 1) / 2; y++) {
            memcpy(uvPlane + (size_t) y * width * bpp, srcUV + (size_t) y * srcImg->strides[1], width * bpp);
        }
    } else {
        CUDA_MEMCPY2D yCpy = {
            .srcMemoryType = CU_MEMORYTYPE_ARRAY,
            .srcArray = srcImg->arrays[0],
            .dstMemoryType = CU_MEMORYTYPE_HOST,
            .dstHost = yPlane,
            .dstPitch = width * bpp,
            .WidthInBytes = width * bpp,
            .Height = height
        };
        CUDA_MEMCPY2D uvCpy = {
            .srcMemoryType = CU_MEMORYTYPE_ARRAY,
            .srcArray = srcImg->arrays[1],
            .dstMemoryType = CU_MEMORYTYPE_HOST,
            .dstHost = uvPlane,
            .dstPitch = width * bpp,
            .WidthInBytes = width * bpp,
            .Height = (height + 1) / 2
        };

        if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&yCpy)) ||
            CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&uvCpy))) {
            goto fail;
        }
    }

    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            int yy, u, v;
            if (is16Bit) {
                const uint16_t *yPlane16 = (const uint16_t*) yPlane;
                const uint16_t *uvPlane16 = (const uint16_t*) uvPlane;
                yy = yPlane16[(size_t) y * width + x] >> sampleInfo.sampleShift;
                const size_t uvIndex = (size_t) (y / 2) * width + (x & ~1u);
                u = uvPlane16[uvIndex] >> sampleInfo.sampleShift;
                v = uvPlane16[uvIndex + 1] >> sampleInfo.sampleShift;
            } else {
                yy = yPlane[(size_t) y * width + x];
                const size_t uvIndex = (size_t) (y / 2) * width + (x & ~1u);
                u = uvPlane[uvIndex];
                v = uvPlane[uvIndex + 1];
            }
            const int c = yy > sampleInfo.yOffset ? yy - sampleInfo.yOffset : 0;
            const int d = u - sampleInfo.uvOffset;
            const int e = v - sampleInfo.uvOffset;
            const uint8_t r = clampU8((sampleInfo.yScale * c + matrix->vToR * e + sampleInfo.rounding) >> sampleInfo.valueShift);
            const uint8_t g = clampU8((sampleInfo.yScale * c - matrix->uToG * d - matrix->vToG * e + sampleInfo.rounding) >> sampleInfo.valueShift);
            const uint8_t b = clampU8((sampleInfo.yScale * c + matrix->uToB * d + sampleInfo.rounding) >> sampleInfo.valueShift);
            if (dstImg->externalMapping != NULL) {
                uint8_t *row = (uint8_t*) dstImg->externalMapping + dstImg->offsets[0] + (size_t) y * dstImg->strides[0];
                writeRgbPixel(row + (size_t) x * 4, (uint32_t) dstImg->fourcc, r, g, b);
            } else {
                const size_t out = ((size_t) y * width + x) * 4;
                argb[out + 0] = b;
                argb[out + 1] = g;
                argb[out + 2] = r;
                argb[out + 3] = 255;
            }
        }
    }

    if (dstImg->externalMapping != NULL) {
        pthread_mutex_unlock(&drv->exportMutex);
        return true;
    }

    CUDA_MEMCPY2D argbCpy = {
        .srcMemoryType = CU_MEMORYTYPE_HOST,
        .srcHost = argb,
        .srcPitch = width * 4,
        .dstMemoryType = CU_MEMORYTYPE_ARRAY,
        .dstArray = dstImg->arrays[0],
        .WidthInBytes = width * 4,
        .Height = height
    };
    bool failed = CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&argbCpy));

    pthread_mutex_unlock(&drv->exportMutex);
    return !failed;

fail:
    pthread_mutex_unlock(&drv->exportMutex);
    return false;
}

/* Bilinear sample of a single-channel 8- or 16-bit plane held in host memory.
 * Coordinates are in plane space and may sit anywhere inside it; they are
 * clamped at the edges. `stride` is in bytes, `channels` is the number of
 * interleaved samples per pixel and `channel` selects one of them (so the
 * packed UV plane of NV12 can be sampled as two separate planes). */
static int bilinearSamplePlane(const uint8_t *plane, uint32_t stride,
                               uint32_t width, uint32_t height,
                               uint32_t bppc, uint32_t channels, uint32_t channel,
                               float fx, float fy) {
    if (width == 0 || height == 0) {
        return 0;
    }
    if (fx < 0.0f) fx = 0.0f;
    if (fy < 0.0f) fy = 0.0f;

    uint32_t x0 = (uint32_t) fx;
    uint32_t y0 = (uint32_t) fy;
    if (x0 >= width)  x0 = width - 1;
    if (y0 >= height) y0 = height - 1;
    uint32_t x1 = x0 + 1 < width  ? x0 + 1 : x0;
    uint32_t y1 = y0 + 1 < height ? y0 + 1 : y0;

    const float tx = fx - (float) x0;
    const float ty = fy - (float) y0;

    const size_t pixelBytes = (size_t) bppc * channels;
    const size_t channelOffset = (size_t) bppc * channel;

    int s[4];
    const uint32_t xs[4] = { x0, x1, x0, x1 };
    const uint32_t ys[4] = { y0, y0, y1, y1 };
    for (int i = 0; i < 4; i++) {
        const uint8_t *p = plane + (size_t) ys[i] * stride + (size_t) xs[i] * pixelBytes + channelOffset;
        s[i] = bppc == 2 ? (int) (*(const uint16_t*) p) : (int) (*p);
    }

    const float top = s[0] + (s[1] - s[0]) * tx;
    const float bottom = s[2] + (s[3] - s[2]) * tx;
    return (int) (top + (bottom - top) * ty + 0.5f);
}

/* Copy one plane of a BackingImage into a host buffer, cropped to `region`.
 * Handles both CUDA-array-backed and externally-mapped (host) images. */
static bool stagePlaneToHost(NVDriver *drv, const BackingImage *img, uint32_t planeIdx,
                             VARectangle region, uint8_t *dstBuf, uint32_t dstStride) {
    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    const NVFormatPlane *p = &fmtInfo->plane[planeIdx];

    const uint32_t planeX = (uint32_t) region.x >> p->ss.x;
    const uint32_t planeY = (uint32_t) region.y >> p->ss.y;
    const uint32_t planeW = (uint32_t) region.width >> p->ss.x;
    const uint32_t planeH = (uint32_t) region.height >> p->ss.y;
    const uint32_t rowBytes = planeW * fmtInfo->bppc * p->channelCount;
    const uint32_t xBytes = planeX * fmtInfo->bppc * p->channelCount;

    if (img->externalMapping != NULL) {
        const uint8_t *srcBase = (const uint8_t*) img->externalMapping + img->offsets[planeIdx];
        for (uint32_t row = 0; row < planeH; row++) {
            memcpy(dstBuf + (size_t) row * dstStride,
                   srcBase + (size_t) (planeY + row) * img->strides[planeIdx] + xBytes,
                   rowBytes);
        }
        return true;
    }

    if (img->arrays[planeIdx] == NULL) {
        return false;
    }
    CUDA_MEMCPY2D cpy = {
        .srcXInBytes = xBytes,
        .srcY = planeY,
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = img->arrays[planeIdx],
        .dstMemoryType = CU_MEMORYTYPE_HOST,
        .dstHost = dstBuf,
        .dstPitch = dstStride,
        .WidthInBytes = rowBytes,
        .Height = planeH,
    };
    return !CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy));
}

/* Write a host ARGB buffer into the destination image at `dstRegion`. */
static bool writeArgbToDestination(NVDriver *drv, BackingImage *dstImg,
                                   const uint8_t *argb, uint32_t argbStride,
                                   VARectangle dstRegion) {
    if (dstImg->externalMapping != NULL) {
        uint8_t *base = (uint8_t*) dstImg->externalMapping + dstImg->offsets[0];
        for (int row = 0; row < dstRegion.height; row++) {
            memcpy(base + (size_t) (dstRegion.y + row) * dstImg->strides[0] + (size_t) dstRegion.x * 4,
                   argb + (size_t) row * argbStride,
                   (size_t) dstRegion.width * 4);
        }
        return true;
    }
    if (dstImg->arrays[0] == NULL) {
        return false;
    }
    CUDA_MEMCPY2D cpy = {
        .srcMemoryType = CU_MEMORYTYPE_HOST,
        .srcHost = argb,
        .srcPitch = argbStride,
        .dstXInBytes = (size_t) dstRegion.x * 4,
        .dstY = (uint32_t) dstRegion.y,
        .dstMemoryType = CU_MEMORYTYPE_ARRAY,
        .dstArray = dstImg->arrays[0],
        .WidthInBytes = (size_t) dstRegion.width * 4,
        .Height = (uint32_t) dstRegion.height,
    };
    return !CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy));
}

/* Host-side YUV -> RGB blit with arbitrary crop and scale.
 *
 * Used when the requested VideoProc geometry is not a 1:1 origin-aligned copy,
 * which the PTX fast path cannot express — its kernels sample the source at the
 * destination coordinate, so they only ever do an identity blit. Chromium's
 * VaapiImageProcessorBackend asks for exactly this shape (source rectangle plus
 * a different output size) whenever the decoded surface cannot be imported into
 * EGL directly, and returning failure there costs the entire stream: Chromium
 * falls back to software decode rather than retrying differently.
 *
 * Luma is sampled bilinearly; chroma is sampled bilinearly in its own
 * (subsampled) plane space, treating the interleaved UV plane as two channels.
 * This runs on the CPU — it is a correctness fallback, not the hot path, and
 * only executes for non-identity geometry. */
static bool resampleYuvToArgb(NVDriver *drv, BackingImage *srcImg, BackingImage *dstImg,
                              VARectangle srcRegion, VARectangle dstRegion,
                              const ColorMatrix *matrix, VideoProcSampleInfo sampleInfo) {
    const NVFormatInfo *srcFmt = &formatsInfo[srcImg->format];
    const uint32_t bppc = srcFmt->bppc;
    const uint32_t sw = (uint32_t) srcRegion.width;
    const uint32_t sh = (uint32_t) srcRegion.height;
    const uint32_t dw = (uint32_t) dstRegion.width;
    const uint32_t dh = (uint32_t) dstRegion.height;

    const uint32_t yStride = sw * bppc;
    const uint32_t uvStride = (sw / 2) * bppc * 2;
    const uint32_t uvHeight = (sh + 1) / 2;
    const size_t ySize = (size_t) yStride * sh;
    const size_t uvSize = (size_t) uvStride * uvHeight;
    const uint32_t argbStride = dw * 4;
    const size_t argbSize = (size_t) argbStride * dh;

    bool ok = false;
    pthread_mutex_lock(&drv->exportMutex);

    if (!ensureCpuVideoProcBuffer(&drv->cpuVideoProcYBuffer, &drv->cpuVideoProcYBufferSize, ySize) ||
        !ensureCpuVideoProcBuffer(&drv->cpuVideoProcUVBuffer, &drv->cpuVideoProcUVBufferSize, uvSize) ||
        !ensureCpuVideoProcBuffer(&drv->cpuVideoProcArgbBuffer, &drv->cpuVideoProcArgbBufferSize, argbSize)) {
        goto out;
    }

    uint8_t *yPlane = drv->cpuVideoProcYBuffer;
    uint8_t *uvPlane = drv->cpuVideoProcUVBuffer;
    uint8_t *argb = drv->cpuVideoProcArgbBuffer;

    if (!stagePlaneToHost(drv, srcImg, 0, srcRegion, yPlane, yStride) ||
        !stagePlaneToHost(drv, srcImg, 1, srcRegion, uvPlane, uvStride)) {
        goto out;
    }

    /* Map destination pixel centres back into the (already cropped) source. */
    const float xScale = (float) sw / (float) dw;
    const float yScale = (float) sh / (float) dh;

    for (uint32_t dy = 0; dy < dh; dy++) {
        const float sy = ((float) dy + 0.5f) * yScale - 0.5f;
        const float cy = (sy - 0.5f) * 0.5f; /* chroma plane is half height */
        uint8_t *outRow = argb + (size_t) dy * argbStride;

        for (uint32_t dx = 0; dx < dw; dx++) {
            const float sx = ((float) dx + 0.5f) * xScale - 0.5f;
            const float cx = (sx - 0.5f) * 0.5f;

            int yy = bilinearSamplePlane(yPlane, yStride, sw, sh, bppc, 1, 0, sx, sy);
            int u  = bilinearSamplePlane(uvPlane, uvStride, sw / 2, uvHeight, bppc, 2, 0, cx, cy);
            int v  = bilinearSamplePlane(uvPlane, uvStride, sw / 2, uvHeight, bppc, 2, 1, cx, cy);

            yy >>= sampleInfo.sampleShift;
            u  >>= sampleInfo.sampleShift;
            v  >>= sampleInfo.sampleShift;

            const int c = yy > sampleInfo.yOffset ? yy - sampleInfo.yOffset : 0;
            const int d = u - sampleInfo.uvOffset;
            const int e = v - sampleInfo.uvOffset;
            const uint8_t r = clampU8((sampleInfo.yScale * c + matrix->vToR * e + sampleInfo.rounding) >> sampleInfo.valueShift);
            const uint8_t g = clampU8((sampleInfo.yScale * c - matrix->uToG * d - matrix->vToG * e + sampleInfo.rounding) >> sampleInfo.valueShift);
            const uint8_t b = clampU8((sampleInfo.yScale * c + matrix->uToB * d + sampleInfo.rounding) >> sampleInfo.valueShift);

            writeRgbPixel(outRow + (size_t) dx * 4, (uint32_t) dstImg->fourcc, r, g, b);
        }
    }

    ok = writeArgbToDestination(drv, dstImg, argb, argbStride, dstRegion);

out:
    pthread_mutex_unlock(&drv->exportMutex);
    return ok;
}

/* Same-format crop and/or scale (e.g. NV12 -> NV12), plane by plane.
 *
 * A pure crop is done on the GPU with cuMemcpy2D source/destination offsets,
 * which is exact and costs nothing extra. A size change falls back to host
 * bilinear resampling, per plane, in the plane's own subsampled space. */
static bool resampleSameFormat(NVDriver *drv, BackingImage *srcImg, BackingImage *dstImg,
                               VARectangle srcRegion, VARectangle dstRegion) {
    const NVFormatInfo *fmtInfo = &formatsInfo[srcImg->format];
    const bool sameSize = srcRegion.width == dstRegion.width &&
                          srcRegion.height == dstRegion.height;

    if (sameSize) {
        for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
            const NVFormatPlane *p = &fmtInfo->plane[i];
            CUDA_MEMCPY2D cpy = {
                .srcXInBytes = ((uint32_t) srcRegion.x >> p->ss.x) * fmtInfo->bppc * p->channelCount,
                .srcY = (uint32_t) srcRegion.y >> p->ss.y,
                .srcMemoryType = CU_MEMORYTYPE_ARRAY,
                .srcArray = srcImg->arrays[i],
                .dstXInBytes = ((uint32_t) dstRegion.x >> p->ss.x) * fmtInfo->bppc * p->channelCount,
                .dstY = (uint32_t) dstRegion.y >> p->ss.y,
                .dstMemoryType = CU_MEMORYTYPE_ARRAY,
                .dstArray = dstImg->arrays[i],
                .WidthInBytes = ((uint32_t) srcRegion.width >> p->ss.x) * fmtInfo->bppc * p->channelCount,
                .Height = (uint32_t) srcRegion.height >> p->ss.y,
            };
            if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy))) {
                return false;
            }
        }
        return true;
    }

    bool ok = true;
    pthread_mutex_lock(&drv->exportMutex);

    for (uint32_t i = 0; i < fmtInfo->numPlanes && ok; i++) {
        const NVFormatPlane *p = &fmtInfo->plane[i];
        const uint32_t sw = (uint32_t) srcRegion.width >> p->ss.x;
        const uint32_t sh = (uint32_t) srcRegion.height >> p->ss.y;
        const uint32_t dw = (uint32_t) dstRegion.width >> p->ss.x;
        const uint32_t dh = (uint32_t) dstRegion.height >> p->ss.y;
        const uint32_t chans = p->channelCount;
        const uint32_t srcStride = sw * fmtInfo->bppc * chans;
        const uint32_t dstStride = dw * fmtInfo->bppc * chans;

        if (sw == 0 || sh == 0 || dw == 0 || dh == 0) {
            continue;
        }
        if (!ensureCpuVideoProcBuffer(&drv->cpuVideoProcYBuffer, &drv->cpuVideoProcYBufferSize,
                                      (size_t) srcStride * sh) ||
            !ensureCpuVideoProcBuffer(&drv->cpuVideoProcArgbBuffer, &drv->cpuVideoProcArgbBufferSize,
                                      (size_t) dstStride * dh)) {
            ok = false;
            break;
        }
        uint8_t *srcBuf = drv->cpuVideoProcYBuffer;
        uint8_t *dstBuf = drv->cpuVideoProcArgbBuffer;

        if (!stagePlaneToHost(drv, srcImg, i, srcRegion, srcBuf, srcStride)) {
            ok = false;
            break;
        }

        const float xScale = (float) sw / (float) dw;
        const float yScale = (float) sh / (float) dh;
        for (uint32_t dy = 0; dy < dh; dy++) {
            const float sy = ((float) dy + 0.5f) * yScale - 0.5f;
            uint8_t *outRow = dstBuf + (size_t) dy * dstStride;
            for (uint32_t dx = 0; dx < dw; dx++) {
                const float sx = ((float) dx + 0.5f) * xScale - 0.5f;
                for (uint32_t ch = 0; ch < chans; ch++) {
                    const int s = bilinearSamplePlane(srcBuf, srcStride, sw, sh,
                                                      fmtInfo->bppc, chans, ch, sx, sy);
                    uint8_t *out = outRow + ((size_t) dx * chans + ch) * fmtInfo->bppc;
                    if (fmtInfo->bppc == 2) {
                        *(uint16_t*) out = (uint16_t) (s > 0xffff ? 0xffff : (s < 0 ? 0 : s));
                    } else {
                        *out = clampU8(s);
                    }
                }
            }
        }

        if (dstImg->externalMapping != NULL) {
            uint8_t *base = (uint8_t*) dstImg->externalMapping + dstImg->offsets[i];
            const uint32_t dstX = ((uint32_t) dstRegion.x >> p->ss.x) * fmtInfo->bppc * chans;
            const uint32_t dstY = (uint32_t) dstRegion.y >> p->ss.y;
            for (uint32_t row = 0; row < dh; row++) {
                memcpy(base + (size_t) (dstY + row) * dstImg->strides[i] + dstX,
                       dstBuf + (size_t) row * dstStride, dstStride);
            }
        } else {
            CUDA_MEMCPY2D cpy = {
                .srcMemoryType = CU_MEMORYTYPE_HOST,
                .srcHost = dstBuf,
                .srcPitch = dstStride,
                .dstXInBytes = ((uint32_t) dstRegion.x >> p->ss.x) * fmtInfo->bppc * chans,
                .dstY = (uint32_t) dstRegion.y >> p->ss.y,
                .dstMemoryType = CU_MEMORYTYPE_ARRAY,
                .dstArray = dstImg->arrays[i],
                .WidthInBytes = dstStride,
                .Height = dh,
            };
            if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy))) {
                ok = false;
            }
        }
    }

    pthread_mutex_unlock(&drv->exportMutex);
    return ok;
}

static bool blitSurfaceBackingImage(NVDriver *drv, NVSurface *src, NVSurface *dst, const VAProcPipelineParameterBuffer *pipeline) {
    if (src == NULL || dst == NULL || pipeline == NULL) {
        return false;
    }

    VARectangle srcRegion = { 0, 0, src->width, src->height };
    VARectangle dstRegion = { 0, 0, dst->width, dst->height };
    if (pipeline->surface_region != NULL) {
        srcRegion = *pipeline->surface_region;
    }
    if (pipeline->output_region != NULL) {
        dstRegion = *pipeline->output_region;
    }

    if (srcRegion.width <= 0 || srcRegion.height <= 0 ||
        dstRegion.width <= 0 || dstRegion.height <= 0 ||
        srcRegion.x < 0 || srcRegion.y < 0 || dstRegion.x < 0 || dstRegion.y < 0 ||
        (uint32_t) (srcRegion.x + srcRegion.width) > src->width ||
        (uint32_t) (srcRegion.y + srcRegion.height) > src->height ||
        (uint32_t) (dstRegion.x + dstRegion.width) > dst->width ||
        (uint32_t) (dstRegion.y + dstRegion.height) > dst->height) {
        LOG("Out-of-bounds VideoProc blit: src=%dx%d+%d+%d (surface %ux%u) dst=%dx%d+%d+%d (surface %ux%u)",
            srcRegion.width, srcRegion.height, srcRegion.x, srcRegion.y, src->width, src->height,
            dstRegion.width, dstRegion.height, dstRegion.x, dstRegion.y, dst->width, dst->height);
        return false;
    }

    /* An origin-aligned, same-size blit is the common case and keeps the GPU
     * fast path below. Anything else — a source crop, a different output size,
     * or a non-zero destination origin — goes through the resampling path. */
    const bool identityGeometry = srcRegion.x == 0 && srcRegion.y == 0 &&
                                  dstRegion.x == 0 && dstRegion.y == 0 &&
                                  srcRegion.width == dstRegion.width &&
                                  srcRegion.height == dstRegion.height;

    waitSurfaceResolved(src);

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), false);
    bool realised = drv->backend->realiseSurface(drv, src) && drv->backend->realiseSurface(drv, dst);
    if (!realised) {
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        return false;
    }

    BackingImage *srcImg = src->backingImage;
    BackingImage *dstImg = dst->backingImage;
    nvSurfaceCopyColorMetadataFromBackingImage(src, srcImg);
    if (srcImg != NULL && dstImg != NULL && (srcImg->format == NV_FORMAT_NV12 || srcImg->format == NV_FORMAT_P010 || srcImg->format == NV_FORMAT_P012) && dstImg->format == NV_FORMAT_ARGB) {
        const VAProcColorStandardType colorStandard = effectiveSurfaceColorStandard(src, pipeline);
        const bool fullRange = effectiveSurfaceColorRangeFull(src, pipeline);
        const ColorMatrix *matrix = colorMatrixForStandard(colorStandard, srcRegion.width, fullRange);
        const VideoProcSampleInfo sampleInfo = videoProcSampleInfoForFormat(srcImg->format, fullRange);
        char srcFourcc[5];
        char dstFourcc[5];
        LOG_DEBUG("VideoProc color matrix: src=%s dst=%s size=%ux%u surface_color_standard=%s(%d) input_matrix_coefficients=%u input_range=%s(%u) decoded_color_standard=%s(%d) decoded_full_range=%d output_color_standard=%s(%d) effective_color_standard=%s(%d) effective_range=%s matrix=%s coeffs=%d,%d,%d,%d sample_shift=%d y_scale=%d y_offset=%d uv_offset=%d value_shift=%d",
            fourccString(formatsInfo[srcImg->format].vaFormat.fourcc, srcFourcc),
            fourccString(formatsInfo[dstImg->format].vaFormat.fourcc, dstFourcc),
            srcRegion.width, srcRegion.height,
            nvColorStandardName(pipeline->surface_color_standard), pipeline->surface_color_standard,
            pipeline->input_color_properties.matrix_coefficients,
            sourceRangeName(pipeline->input_color_properties.color_range), pipeline->input_color_properties.color_range,
            nvColorStandardName(src->colorStandard), src->colorStandard, src->colorRangeFull,
            nvColorStandardName(pipeline->output_color_standard), pipeline->output_color_standard,
            nvColorStandardName(colorStandard), colorStandard,
            effectiveRangeName(fullRange),
            colorMatrixName(matrix), matrix->vToR, matrix->uToG, matrix->vToG, matrix->uToB,
            sampleInfo.sampleShift, sampleInfo.yScale, sampleInfo.yOffset, sampleInfo.uvOffset, sampleInfo.valueShift);
        bool ret = identityGeometry
            ? convertNV12ToARGB(drv, srcImg, dstImg, srcRegion.width, srcRegion.height, matrix, sampleInfo)
            : resampleYuvToArgb(drv, srcImg, dstImg, srcRegion, dstRegion, matrix, sampleInfo);
        bool popFailed = CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        if (!ret) {
            return false;
        }
        if (popFailed) {
            return false;
        }
        goto done;
    }

    if (srcImg == NULL || dstImg == NULL || srcImg->format != dstImg->format) {
        LOG("Unsupported VideoProc formats: %d -> %d",
            srcImg != NULL ? srcImg->format : NV_FORMAT_NONE,
            dstImg != NULL ? dstImg->format : NV_FORMAT_NONE);
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        return false;
    }

    const NVFormatInfo *fmtInfo = &formatsInfo[srcImg->format];

    if (!identityGeometry) {
        const bool ok = resampleSameFormat(drv, srcImg, dstImg, srcRegion, dstRegion);
        const bool popFailed = CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        if (!ok || popFailed) {
            return false;
        }
        goto done;
    }

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        const NVFormatPlane *p = &fmtInfo->plane[i];
        CUDA_MEMCPY2D cpy = {
            .srcMemoryType = CU_MEMORYTYPE_ARRAY,
            .srcArray = srcImg->arrays[i],
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = dstImg->arrays[i],
            .WidthInBytes = ((uint32_t) srcRegion.width >> p->ss.x) * fmtInfo->bppc * p->channelCount,
            .Height = (uint32_t) srcRegion.height >> p->ss.y
        };

        if (i == fmtInfo->numPlanes - 1) {
            CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy));
        } else {
            CHECK_CUDA_RESULT(drv->cu->cuMemcpy2DAsync(&cpy, 0));
        }
    }
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), false);

done:
    pthread_mutex_lock(&dst->mutex);
    dst->context = src->context;
    dst->progressiveFrame = src->progressiveFrame;
    dst->topFieldFirst = src->topFieldFirst;
    dst->secondField = src->secondField;
    dst->decodeFailed = src->decodeFailed;
    nvSurfaceCopyColorMetadata(dst, src);
    pthread_mutex_unlock(&dst->mutex);

    // Clears both the surface and its backing-image resolving flags and wakes
    // any waiter (vaSyncSurface / a later blit that reuses this surface).
    setSurfaceResolving(dst, false);

    return true;
}

// The destination (render target) was marked resolving in nvBeginPicture.
// Clear it on every failure path too, so a later vaSyncSurface doesn't block
// forever on a blit we never performed.
static bool copySurfaceBackingImage(NVDriver *drv, NVSurface *src, NVSurface *dst, const VAProcPipelineParameterBuffer *pipeline) {
    if (blitSurfaceBackingImage(drv, src, dst, pipeline)) {
        return true;
    }
    setSurfaceResolving(dst, false);
    return false;
}

static VAStatus nvBeginPicture(
        VADriverContextP ctx,
        VAContextID context,
        VASurfaceID render_target
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    pthread_mutex_lock(&drv->objectCreationMutex);
    NVContext *nvCtx = (NVContext*) nvGetObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);
    NVSurface *surface = (NVSurface*) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, render_target);

    if (nvCtx == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    if (surface == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    VAContextID previousContext = surface->contextId;

    if (nvCtx->entrypoint == VAEntrypointVideoProc) {
        bool destroying = nvCtx->videoProcDestroying;
        if (destroying || !surfaceAcquireVideoProcRead(surface)) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return destroying ? VA_STATUS_ERROR_INVALID_CONTEXT : VA_STATUS_ERROR_INVALID_SURFACE;
        }
        nvCtx->activeVideoProcCalls++;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        waitSurfaceResolved(surface);
        pthread_mutex_lock(&drv->objectCreationMutex);
        if (nvCtx->videoProcDestroying || surface->destroying) {
            bool destroying = nvCtx->videoProcDestroying;
            pthread_mutex_unlock(&drv->objectCreationMutex);
            surfaceReleaseVideoProcRead(surface);
            endVideoProcCall(drv, nvCtx, false);
            return destroying ? VA_STATUS_ERROR_INVALID_CONTEXT : VA_STATUS_ERROR_INVALID_SURFACE;
        }
        surface->contextId = context;
        setSurfaceResolving(surface, true);
        nvCtx->renderTarget = surface;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        surfaceReleaseVideoProcRead(surface);
        endVideoProcCall(drv, nvCtx, false);
        return VA_STATUS_SUCCESS;
    }
    if (nvCtx->decodeDestroying || (!nvCtx->isEncode && nvCtx->codec == NULL)) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (nvCtx->codec != NULL && nvCtx->codec->checkPicture != NULL) {
        VAStatus status = nvCtx->codec->checkPicture(nvCtx, NV_PICTURE_BEGIN);
        if (status != VA_STATUS_SUCCESS) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return status;
        }
    }
    nvCtx->activeDecodeCalls++;
    pthread_mutex_unlock(&drv->objectCreationMutex);

    if (nvCtx->isEncode) {
        VAStatus encodeStatus = nvenc_dispatch_begin_picture(nvCtx, surface);
        endDecodeCall(drv, nvCtx);
        return encodeStatus;
    }

    if (previousContext != VA_INVALID_ID && previousContext != context) {
        // The old resolver may still be using the surface even if it has not
        // allocated a backing image yet. Wait before changing its picture index
        // or assigning it to another decoder.
        waitSurfaceResolved(surface);
        //this surface was last used on a different context, we need to free up the backing image (it might not be the correct size)
        if (surface->backingImage != NULL) {
            detachBackingImageFromSurface(drv, surface);
        }
        //...and hand its picture index back to the context that assigned it
        pthread_mutex_lock(&drv->objectCreationMutex);
        releasePictureIdxLocked(drv, surface);
        pthread_mutex_unlock(&drv->objectCreationMutex);
    }

    VAStatus decoderStatus = recreateDecoderForSurface(nvCtx, surface);
    if (decoderStatus != VA_STATUS_SUCCESS) {
        endDecodeCall(drv, nvCtx);
        return decoderStatus;
    }

    pthread_mutex_lock(&drv->objectCreationMutex);
    //if this surface doesn't hold a picture index, give it one
    if (surface->pictureIdx == -1 && !acquirePictureIdxLocked(drv, nvCtx, surface)) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        LOG("All %d picture indices are held by surfaces that are still resolving", nvCtx->surfaceCount);
        endDecodeCall(drv, nvCtx);
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    touchPictureIdx(drv, surface);
    surface->contextId = context;
    //the encode paths need the context
    //itself, so keep the back-pointer in step with the ID
    surface->context = nvCtx;
    pthread_mutex_unlock(&drv->objectCreationMutex);
    setSurfaceResolving(surface, true);

    memset(&nvCtx->pPicParams, 0, sizeof(CUVIDPICPARAMS));
    nvCtx->renderTarget = surface;
    nvCtx->displayTarget = surface;
    nvCtx->renderTarget->progressiveFrame = true; //assume we're producing progressive frame unless the codec says otherwise
    nvSurfaceResetColorMetadata(nvCtx->renderTarget);
    nvCtx->pPicParams.CurrPicIdx = nvCtx->renderTarget->pictureIdx;
    if (nvCtx->codec != NULL && nvCtx->codec->beginPicture != NULL) {
        nvCtx->codec->beginPicture(nvCtx, render_target);
    }

    endDecodeCall(drv, nvCtx);
    return VA_STATUS_SUCCESS;
}

/* nvRenderPictureEncode moved to src/nvenc_dispatch.c (see nvenc.h). */

static VAStatus nvRenderPicture(
        VADriverContextP ctx,
        VAContextID context,
        VABufferID *buffers,
        int num_buffers
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    pthread_mutex_lock(&drv->objectCreationMutex);
    NVContext *nvCtx = (NVContext*) nvGetObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);

    if (nvCtx == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    if (nvCtx->entrypoint == VAEntrypointVideoProc) {
        if (nvCtx->videoProcDestroying) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return VA_STATUS_ERROR_INVALID_CONTEXT;
        }
        NVSurface *renderTarget = nvCtx->renderTarget;
        if (!surfaceAcquireVideoProcRead(renderTarget)) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        nvCtx->activeVideoProcCalls++;
        nvCtx->activeVideoProcRenders++;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        VAStatus status = VA_STATUS_SUCCESS;
        bool processed = false;
        for (int i = 0; i < num_buffers; i++) {
            NVBuffer *buf = (NVBuffer*) nvGetObjectPtr(drv, OBJECT_TYPE_BUFFER, buffers[i]);
            if (buf == NULL || buf->ptr == NULL || buf->bufferType != VAProcPipelineParameterBufferType) {
                LOG("Invalid VideoProc buffer detected, skipping: %d", buffers[i]);
                continue;
            }

            nvStatsIncrement(drv, NV_STAT_VIDEOPROC_REQUESTS);
            VAProcPipelineParameterBuffer *pipeline = (VAProcPipelineParameterBuffer*) buf->ptr;
            pthread_mutex_lock(&drv->objectCreationMutex);
            NVSurface *src = (NVSurface*) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, pipeline->surface);
            if (!surfaceAcquireVideoProcRead(src)) {
                src = NULL;
            }
            pthread_mutex_unlock(&drv->objectCreationMutex);
            // copySurfaceBackingImage always clears the render target's resolving
            // flag, on both success and every failure path.
            const bool copied = copySurfaceBackingImage(drv, src, renderTarget, pipeline);
            surfaceReleaseVideoProcRead(src);
            if (!copied) {
                status = VA_STATUS_ERROR_OPERATION_FAILED;
                break;
            }
        }

        // If no pipeline buffer touched the render target, it was still marked
        // resolving in nvBeginPicture; clear it so vaSyncSurface can't hang.
        if (!processed) {
            setSurfaceResolving(renderTarget, false);
        }

        surfaceReleaseVideoProcRead(renderTarget);
        endVideoProcCall(drv, nvCtx, true);
        return status;
    }
    if (nvCtx->decodeDestroying || (!nvCtx->isEncode && nvCtx->codec == NULL)) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (nvCtx->codec != NULL && nvCtx->codec->checkPicture != NULL) {
        VAStatus status = nvCtx->codec->checkPicture(nvCtx, NV_PICTURE_RENDER);
        if (status != VA_STATUS_SUCCESS) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return status;
        }
    }
    nvCtx->activeDecodeCalls++;
    pthread_mutex_unlock(&drv->objectCreationMutex);

    if (nvCtx->codec != NULL && nvCtx->codec->renderPicture != NULL) {
        VAStatus status = nvCtx->codec->renderPicture(nvCtx, buffers, num_buffers);
        endDecodeCall(drv, nvCtx);
        return status;
    }
    for (int i = 0; i < num_buffers; i++) {
        NVBuffer *buf = (NVBuffer*) nvGetObjectPtr(drv, OBJECT_TYPE_BUFFER, buffers[i]);
        if (buf == NULL || buf->ptr == NULL || (unsigned int) buf->bufferType >= VABufferTypeMax) {
            LOG("Invalid buffer detected, skipping: %d", buffers[i]);
            continue;
        }

        if (nvCtx->isEncode) {
            nvRenderPictureEncode(nvCtx, buf);
            continue;
        }

        CUVIDPICPARAMS *picParams = &nvCtx->pPicParams;
        HandlerFunc func = nvCtx->codec->handlers[buf->bufferType];
        if (func != NULL) {
            func(nvCtx, buf, picParams);
        } else {
            LOG("Unhandled buffer type: %d", buf->bufferType);
        }
    }

    endDecodeCall(drv, nvCtx);
    return VA_STATUS_SUCCESS;
}

/* nvEndPictureEncode + nvEndPictureEncodeIPC moved to src/nvenc_dispatch.c (see nvenc.h). */

/* Whether the decoder's display area differs from the size of the frame that
 * is about to be decoded. Only AV1 requests a size; other codecs leave it 0. */
static bool nvDisplayAreaNeedsUpdate(const NVContext *nvCtx) {
    if (nvCtx->requestedDisplayWidth == 0 || nvCtx->requestedDisplayHeight == 0) {
        return false;
    }
    const uint32_t appliedWidth = nvCtx->appliedDisplayWidth != 0 ? nvCtx->appliedDisplayWidth : nvCtx->width;
    const uint32_t appliedHeight = nvCtx->appliedDisplayHeight != 0 ? nvCtx->appliedDisplayHeight : nvCtx->height;
    return nvCtx->requestedDisplayWidth != appliedWidth || nvCtx->requestedDisplayHeight != appliedHeight;
}

/* Point the decoder's display area at the size of the frame being decoded.
 *
 * An AV1 frame can be coded smaller than the sequence maximum that the context
 * and its surfaces were created with (frame_size_override_flag). NVDEC does not
 * crop such a frame, it stretches it to fill the display area. So crop the
 * display area to the real frame size and place it unscaled in the top-left
 * corner of the unchanged, surface-sized target; the backend copy then keeps
 * working with the layout it already expects.
 *
 * Must be called with the CUDA context pushed. NVDEC refuses this before the
 * decoder has decoded a picture, which is why nvEndPicture applies the first
 * change right after the first decode. The applied size is only recorded on
 * success, so a refused change is simply tried again on the next picture. */
static void nvApplyRequestedDisplayArea(NVContext *nvCtx) {
    uint32_t width = nvCtx->requestedDisplayWidth;
    uint32_t height = nvCtx->requestedDisplayHeight;

    //match the chroma alignment nvCreateContext applies to the display area
    if (nvCtx->decoderChromaFormat == cudaVideoChromaFormat_420 ||
        nvCtx->decoderChromaFormat == cudaVideoChromaFormat_422) {
        width = (width + 1) & ~1u;
    }
    if (nvCtx->decoderChromaFormat == cudaVideoChromaFormat_420) {
        height = (height + 1) & ~1u;
    }

    CUVIDRECONFIGUREDECODERINFO info = {
        .ulWidth = nvCtx->width,
        .ulHeight = nvCtx->height,
        .ulTargetWidth = nvCtx->width,
        .ulTargetHeight = nvCtx->height,
        .ulNumDecodeSurfaces = nvCtx->surfaceCount,
        .display_area = { .left = 0, .top = 0, .right = (short) width, .bottom = (short) height },
        .target_rect = { .left = 0, .top = 0, .right = (short) width, .bottom = (short) height },
    };
    if (CHECK_CUDA_RESULT(cv->cuvidReconfigureDecoder(nvCtx->decoder, &info))) {
        LOG("Unable to set decoder display area to %ux%u", width, height);
        return;
    }

    LOG_DEBUG("Decoder display area set to %ux%u (surfaces %ux%u)", width, height, nvCtx->width, nvCtx->height);
    nvCtx->appliedDisplayWidth = nvCtx->requestedDisplayWidth;
    nvCtx->appliedDisplayHeight = nvCtx->requestedDisplayHeight;
}

static VAStatus nvEndPicture(
        VADriverContextP ctx,
        VAContextID context
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    pthread_mutex_lock(&drv->objectCreationMutex);
    NVContext *nvCtx = (NVContext*) nvGetObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);

    if (nvCtx != NULL && nvCtx->entrypoint == VAEntrypointVideoProc) {
        bool destroying = nvCtx->videoProcDestroying;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return destroying ? VA_STATUS_ERROR_INVALID_CONTEXT : VA_STATUS_SUCCESS;
    }
    if (nvCtx == NULL || nvCtx->decodeDestroying) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    /* Encode contexts have no NVDEC decoder, so the decoder check below does
     * not apply to them. They still take part in the decode-call accounting so
     * context teardown waits for an in-flight vaEndPicture. */
    if (nvCtx->isEncode) {
        nvCtx->activeDecodeCalls++;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        VAStatus encodeStatus = nvEndPictureEncode(drv, nvCtx);
        endDecodeCall(drv, nvCtx);
        return encodeStatus;
    }

    if (nvCtx->decoder == NULL || nvCtx->codec == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (nvCtx->codec != NULL && nvCtx->codec->checkPicture != NULL) {
        VAStatus status = nvCtx->codec->checkPicture(nvCtx, NV_PICTURE_END);
        if (status != VA_STATUS_SUCCESS) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return status;
        }
    }
    nvCtx->activeDecodeCalls++;
    pthread_mutex_unlock(&drv->objectCreationMutex);

    CUVIDPICPARAMS *picParams = &nvCtx->pPicParams;

    if (nvCtx->codec != NULL && nvCtx->codec->prepareDecode != NULL) {
        VAStatus status = nvCtx->codec->prepareDecode(nvCtx);
        if (status != VA_STATUS_SUCCESS) {
            endDecodeCall(drv, nvCtx);
            return status;
        }
    }

    picParams->pBitstreamData = nvCtx->bitstreamBuffer.buf;
    picParams->pSliceDataOffsets = nvCtx->sliceOffsets.buf;
    nvCtx->bitstreamBuffer.size = 0;
    nvCtx->sliceOffsets.size = 0;

    if (CHECK_CUDA_RESULT(cu->cuCtxPushCurrent(drv->cudaContext))) {
        if (nvCtx->codec != NULL && nvCtx->codec->abortPicture != NULL) nvCtx->codec->abortPicture(nvCtx);
        endDecodeCall(drv, nvCtx);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (nvCtx->decoderHasDecoded && nvDisplayAreaNeedsUpdate(nvCtx)) {
        //frames already queued were decoded for the old size and are cropped
        //when they are mapped, so let them finish before changing the display area
        waitSurfaceResolved(nvCtx->lastQueuedSurface);
        nvApplyRequestedDisplayArea(nvCtx);
    }
    CUresult result = cv->cuvidDecodePicture(nvCtx->decoder, picParams);
    if (result == CUDA_SUCCESS) {
        if (!nvCtx->decoderHasDecoded && nvDisplayAreaNeedsUpdate(nvCtx)) {
            //the first reconfigure is only accepted once something has been decoded,
            //and has to land before this picture reaches the resolve thread
            nvApplyRequestedDisplayArea(nvCtx);
        }
        nvCtx->decoderHasDecoded = true;
    }
    if (CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL))) {
        if (nvCtx->codec != NULL && nvCtx->codec->abortPicture != NULL) nvCtx->codec->abortPicture(nvCtx);
        endDecodeCall(drv, nvCtx);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    nvStatsIncrement(drv, NV_STAT_DECODE_PICTURES);

    VAStatus status = VA_STATUS_SUCCESS;

    if (result != CUDA_SUCCESS) {
        LOG("cuvidDecodePicture failed: %d", result);
        status = VA_STATUS_ERROR_DECODING_ERROR;
    }
    //LOG("Decoded frame successfully to idx: %d (%p)", picParams->CurrPicIdx, nvCtx->renderTarget);

    // Codecs can defer publication until a complete output picture is available.
    NVSurface *surface = nvCtx->displayTarget != NULL ? nvCtx->displayTarget : nvCtx->renderTarget;
    surface->topFieldFirst = !picParams->bottom_field_flag;
    if (nvCtx->codec != NULL && nvCtx->codec->finishDecode != NULL && !nvCtx->codec->finishDecode(nvCtx, status)) {
        endDecodeCall(drv, nvCtx);
        return status;
    }
    if (surface != nvCtx->renderTarget) {
        setSurfaceResolving(surface, true);
        setSurfaceResolving(nvCtx->renderTarget, false);
    }

    // Keep the context ID update synchronized with context teardown and the
    // next BeginPicture's read of the prior owner.
    pthread_mutex_lock(&drv->objectCreationMutex);
    surface->contextId = context;
    pthread_mutex_unlock(&drv->objectCreationMutex);
    surface->secondField = picParams->second_field;
    surface->decodeFailed = status != VA_STATUS_SUCCESS;

    // read == write means empty. Grow the ring before the producer catches the
    // reader so queued surfaces cannot be overwritten or silently lost.
    pthread_mutex_lock(&nvCtx->resolveMutex);
    if (nvCtx->resolveThreadFailed || nvCtx->exiting) {
        pthread_mutex_unlock(&nvCtx->resolveMutex);
        setSurfaceResolving(surface, false);
        endDecodeCall(drv, nvCtx);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (nvCtx->surfaceQueueCapacity == 0 ||
        (nvCtx->surfaceQueueWriteIdx + 1) % nvCtx->surfaceQueueCapacity == nvCtx->surfaceQueueReadIdx) {
        size_t oldCapacity = nvCtx->surfaceQueueCapacity;
        size_t newCapacity = oldCapacity == 0 ? SURFACE_QUEUE_SIZE : oldCapacity * 2;
        if (newCapacity < oldCapacity || newCapacity > SIZE_MAX / sizeof(*nvCtx->surfaceQueue)) {
            pthread_mutex_unlock(&nvCtx->resolveMutex);
            setSurfaceResolving(surface, false);
            endDecodeCall(drv, nvCtx);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        NVSurface **expanded = calloc(newCapacity, sizeof(*expanded));
        if (expanded == NULL) {
            pthread_mutex_unlock(&nvCtx->resolveMutex);
            setSurfaceResolving(surface, false);
            endDecodeCall(drv, nvCtx);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        size_t queued = oldCapacity == 0 ? 0 : oldCapacity - 1;
        for (size_t i = 0; i < queued; i++) {
            expanded[i] = nvCtx->surfaceQueue[(nvCtx->surfaceQueueReadIdx + i) % oldCapacity];
        }
        free(nvCtx->surfaceQueue);
        nvCtx->surfaceQueue = expanded;
        nvCtx->surfaceQueueCapacity = newCapacity;
        nvCtx->surfaceQueueReadIdx = 0;
        nvCtx->surfaceQueueWriteIdx = queued;
    }
    nvCtx->surfaceQueue[nvCtx->surfaceQueueWriteIdx] = surface;
    nvCtx->surfaceQueueWriteIdx = (nvCtx->surfaceQueueWriteIdx + 1) % nvCtx->surfaceQueueCapacity;
    nvCtx->lastQueuedSurface = surface;
    pthread_mutex_unlock(&nvCtx->resolveMutex);

    //Wake up the resolve thread
    pthread_cond_signal(&nvCtx->resolveCondition);

    // An exported dma-buf carries no fence, and NVIDIA's GL would not wait on
    // one anyway, so a client that imports it once and never calls
    // vaSyncSurface (Chrome) samples whatever the backing image holds the moment
    // it composites. When it shows a frame right after decoding it, as it does
    // when stepping through a paused video, that is still the surface's previous
    // frame. For exported surfaces, return only once the frame is in the backing
    // image. Surfaces that are only read through vaGetImage and friends keep the
    // asynchronous resolve, since those calls wait for it themselves.
    if (atomic_load(&surface->exported)) {
        waitSurfaceResolved(surface);
    }

    endDecodeCall(drv, nvCtx);
    return status;
}

static VAStatus nvSyncSurface(
        VADriverContextP ctx,
        VASurfaceID render_target
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVSurface *surface = nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, render_target);

    if (surface == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    /* Encode is synchronous — EndPicture blocks until encode is done */
    if (surface->context != NULL && surface->context->isEncode) {
        return VA_STATUS_SUCCESS;
    }

    //LOG("Syncing on surface: %d (%p)", surface->pictureIdx, surface);

    waitSurfaceResolved(surface);

    //LOG("Surface %d resolved (%p)", surface->pictureIdx, surface);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvQuerySurfaceStatus(
        VADriverContextP ctx,
        VASurfaceID render_target,
        VASurfaceStatus *status	/* out */
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQuerySurfaceError(
        VADriverContextP ctx,
        VASurfaceID render_target,
        VAStatus error_status,
        void **error_info /*out*/
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvPutSurface(
        VADriverContextP ctx,
        VASurfaceID surface,
        void* draw, /* Drawable of window system */
        short srcx,
        short srcy,
        unsigned short srcw,
        unsigned short srch,
        short destx,
        short desty,
        unsigned short destw,
        unsigned short desth,
        VARectangle *cliprects, /* client supplied clip list */
        unsigned int number_cliprects, /* number of clip rects in the clip list */
        unsigned int flags /* de-interlacing flags */
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQueryImageFormats(
        VADriverContextP ctx,
        VAImageFormat *format_list,        /* out */
        int *num_formats           /* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    //LOG("In %s", __func__);

    *num_formats = 0;
    for (unsigned int i = NV_FORMAT_NONE + 1; i < ARRAY_SIZE(formatsInfo); i++) {
        if (formatsInfo[i].is16bits && !drv->supports16BitSurface) {
            continue;
        }
        if (formatsInfo[i].isYuv444 && !drv->supports444Surface) {
            continue;
        }
        format_list[(*num_formats)++] = formatsInfo[i].vaFormat;
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateImage(
        VADriverContextP ctx,
        VAImageFormat *format,
        int width,
        int height,
        VAImage *image     /* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVFormat nvFormat = nvFormatFromVaFormat(format->fourcc);
    const NVFormatInfo *fmtInfo = &formatsInfo[nvFormat];
    const NVFormatPlane *p = fmtInfo->plane;

    if (nvFormat == NV_FORMAT_NONE) {
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }

    Object imageObj = nvAllocateObject(drv, OBJECT_TYPE_IMAGE, sizeof(NVImage));
    image->image_id = imageObj->id;

    //LOG("created image id: %d", imageObj->id);

    NVImage *img = (NVImage*) imageObj->obj;
    img->width = width;
    img->height = height;
    img->format = nvFormat;

    //allocate buffer to hold image when we copy down from the GPU
    //TODO could probably put these in a pool, they appear to be allocated, used, then freed
    Object imageBufferObject = nvAllocateObject(drv, OBJECT_TYPE_BUFFER, sizeof(NVBuffer));
    NVBuffer *imageBuffer = (NVBuffer*) imageBufferObject->obj;
    imageBuffer->bufferType = VAImageBufferType;
    imageBuffer->size = 0;
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        imageBuffer->size += ((width * height) >> (p[i].ss.x + p[i].ss.y)) * fmtInfo->bppc * p[i].channelCount;
    }
    imageBuffer->elements = 1;
    imageBuffer->ptr = memalign(16, imageBuffer->size);

    img->imageBuffer = imageBuffer;

    memcpy(&image->format, format, sizeof(VAImageFormat));
    image->buf = imageBufferObject->id;	/* image data buffer */
    /*
     * Image data will be stored in a buffer of type VAImageBufferType to facilitate
     * data store on the server side for optimal performance. The buffer will be
     * created by the CreateImage function, and proper storage allocated based on the image
     * size and format. This buffer is managed by the library implementation, and
     * accessed by the client through the buffer Map/Unmap functions.
     */
    image->width = width;
    image->height = height;
    image->data_size = imageBuffer->size;
    image->num_planes = fmtInfo->numPlanes;	/* can not be greater than 3 */
    /*
     * An array indicating the scanline pitch in bytes for each plane.
     * Each plane may have a different pitch. Maximum 3 planes for planar formats
     */
    for (uint32_t i = 0; i < 3; i++) {
        image->pitches[i] = i < fmtInfo->numPlanes ? (width >> p[i].ss.x) * fmtInfo->bppc * p[i].channelCount : 0;
    }
    /*
     * An array indicating the byte offset from the beginning of the image data
     * to the start of each plane.
     */
    image->offsets[0] = 0;
    image->offsets[1] = image->offsets[0] + ((width * height) >> (p[0].ss.x + p[0].ss.y)) * fmtInfo->bppc * p[0].channelCount;
    image->offsets[2] = image->offsets[1] + ((width * height) >> (p[1].ss.x + p[1].ss.y)) * fmtInfo->bppc * p[1].channelCount;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvDeriveImage(
        VADriverContextP ctx,
        VASurfaceID surface,
        VAImage *image     /* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVSurface *surfaceObj = (NVSurface*) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, surface);

    if (surfaceObj == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    /* IPC-encode-only mode (Steam's ffmpeg writes captured frames via
     * vaMapBuffer into a host-memory image that the helper reads over IPC). */
    if (!drv->cudaAvailable) {
        return nvenc_dispatch_derive_image_hostmem(drv, surfaceObj, surface, image);
    }

    /* Normal CUDA path: not supported */
    return VA_STATUS_ERROR_OPERATION_FAILED;
}

static VAStatus nvDestroyImage(
        VADriverContextP ctx,
        VAImageID image
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVImage *img = (NVImage*) nvGetObjectPtr(drv, OBJECT_TYPE_IMAGE, image);

    if (img == NULL) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }

    Object imageBufferObj = getObjectByPtr(drv, OBJECT_TYPE_BUFFER, img->imageBuffer);

    if (imageBufferObj != NULL) {
        /* For derived images, the buffer ptr is shared with the surface's
         * hostPixelData — don't free it (the surface owns the memory).
         * For regular images (from vaCreateImage), we own the buffer. */
        if (img->imageBuffer->ptr != NULL && img->imageBuffer->offset != (size_t)-1) {
            free(img->imageBuffer->ptr);
        }

        deleteObject(drv, imageBufferObj->id);
    }

    deleteObject(drv, image);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvSetImagePalette(
            VADriverContextP ctx,
            VAImageID image,
            /*
                 * pointer to an array holding the palette data.  The size of the array is
                 * num_palette_entries * entry_bytes in size.  The order of the components
                 * in the palette is described by the component_order in VAImage struct
                 */
                unsigned char *palette
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvGetImage(
        VADriverContextP ctx,
        VASurfaceID surface,
        int x,     /* coordinates of the upper left source pixel */
        int y,
        unsigned int width, /* width and height of the region */
        unsigned int height,
        VAImageID image
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    NVSurface *surfaceObj = (NVSurface*) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, surface);
    NVImage *imageObj = (NVImage*) nvGetObjectPtr(drv, OBJECT_TYPE_IMAGE, image);

    if (surfaceObj == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    if (imageObj == NULL) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }

    const NVFormatInfo *fmtInfo = &formatsInfo[imageObj->format];
    uint32_t offset = 0;

    //wait for the surface to be decoded
    nvSyncSurface(ctx, surface);

    /* What this actually needs is a realised backing image, not a decode
     * context: vaGetImage carries no such requirement in VA-API, and a surface
     * can legitimately hold pixels without ever having been a decode target —
     * a VideoProc blit destination, or anything the client filled with
     * vaPutImage. Checking the owning context instead made those unreadable. */
    if (surfaceObj->backingImage == NULL) {
        /* A surface that was a decode target but has no image means the resolve
         * failed; one that never was simply has no pixels to read yet. */
        return surfaceObj->contextId != VA_INVALID_ID ? VA_STATUS_ERROR_DECODING_ERROR
                                                      : VA_STATUS_ERROR_INVALID_SURFACE;
    }

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        const NVFormatPlane *p = &fmtInfo->plane[i];
        CUDA_MEMCPY2D memcpy2d = {
        .srcXInBytes = 0, .srcY = 0,
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = surfaceObj->backingImage->arrays[i],

        .dstXInBytes = 0, .dstY = 0,
        .dstMemoryType = CU_MEMORYTYPE_HOST,
        .dstHost = (char *)imageObj->imageBuffer->ptr + offset,
        .dstPitch = (width >> p->ss.x) * fmtInfo->bppc * p->channelCount,

        .WidthInBytes = (width >> p->ss.x) * fmtInfo->bppc * p->channelCount,
        .Height = height >> p->ss.y
        };

        CUresult result = cu->cuMemcpy2D(&memcpy2d);
        if (result != CUDA_SUCCESS) {
            LOG("cuMemcpy2D failed: %d", result);
            return VA_STATUS_ERROR_DECODING_ERROR;
        }
        offset += ((width * height) >> (p->ss.x + p->ss.y)) * fmtInfo->bppc * p->channelCount;
    }
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvPutImage(
        VADriverContextP ctx,
        VASurfaceID surface,
        VAImageID image,
        int src_x,
        int src_y,
        unsigned int src_width,
        unsigned int src_height,
        int dest_x,
        int dest_y,
        unsigned int dest_width,
        unsigned int dest_height
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    NVSurface *surfaceObj = (NVSurface*) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, surface);
    NVImage *imageObj = (NVImage*) nvGetObjectPtr(drv, OBJECT_TYPE_IMAGE, image);

    if (surfaceObj == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (imageObj == NULL) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }

    const NVFormatInfo *fmtInfo = &formatsInfo[imageObj->format];

    /* IPC-encode-only mode (CUDA unavailable): stash pixel data in the
     * surface's host store for later transmission over the IPC channel. */
    if (!drv->cudaAvailable) {
        return nvenc_dispatch_put_image_hostmem(surfaceObj, imageObj);
    }

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    /* Ensure the surface has a backing image to write into */
    if (!drv->backend->realiseSurface(drv, surfaceObj)) {
        LOG("PutImage: failed to realise surface");
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    BackingImage *backImg = surfaceObj->backingImage;
    if (backImg == NULL) {
        LOG("PutImage: no backing image");
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    /* Copy each plane from host memory (image buffer) to GPU (CUarray).
     * Apply source/destination offsets per the VA-API spec. */
    uint32_t copyWidth = src_width > 0 ? src_width : imageObj->width;
    uint32_t copyHeight = src_height > 0 ? src_height : imageObj->height;
    uint32_t imgWidth = imageObj->width;
    uint32_t imgHeight = imageObj->height;
    uint32_t imgPlaneOffset = 0;

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        const NVFormatPlane *p = &fmtInfo->plane[i];
        /* Subsampled offsets and dimensions */
        uint32_t planeSrcX = (uint32_t)((src_x > 0 ? src_x : 0)) >> p->ss.x;
        uint32_t planeSrcY = (uint32_t)((src_y > 0 ? src_y : 0)) >> p->ss.y;
        uint32_t planeDstX = (uint32_t)((dest_x > 0 ? dest_x : 0)) >> p->ss.x;
        uint32_t planeDstY = (uint32_t)((dest_y > 0 ? dest_y : 0)) >> p->ss.y;
        uint32_t planeCopyW = copyWidth >> p->ss.x;
        uint32_t planeCopyH = copyHeight >> p->ss.y;
        uint32_t imgPlanePitch = (imgWidth >> p->ss.x) * fmtInfo->bppc * p->channelCount;

        CUDA_MEMCPY2D memcpy2d = {
            .srcXInBytes = planeSrcX * fmtInfo->bppc * p->channelCount,
            .srcY = planeSrcY,
            .srcMemoryType = CU_MEMORYTYPE_HOST,
            .srcHost = (char*)imageObj->imageBuffer->ptr + imgPlaneOffset,
            .srcPitch = imgPlanePitch,

            .dstXInBytes = planeDstX * fmtInfo->bppc * p->channelCount,
            .dstY = planeDstY,
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = backImg->arrays[i],

            .WidthInBytes = planeCopyW * fmtInfo->bppc * p->channelCount,
            .Height = planeCopyH,
        };

        CUresult result = cu->cuMemcpy2D(&memcpy2d);
        if (result != CUDA_SUCCESS) {
            LOG("PutImage: cuMemcpy2D failed for plane %u: %d", i, result);
            CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        imgPlaneOffset += ((imgWidth * imgHeight) >> (p->ss.x + p->ss.y)) * fmtInfo->bppc * p->channelCount;
    }

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
    return VA_STATUS_SUCCESS;
}

static VAStatus nvQuerySubpictureFormats(
        VADriverContextP ctx,
        VAImageFormat *format_list,        /* out */
        unsigned int *flags,       /* out */
        unsigned int *num_formats  /* out */
    )
{
    LOG("In %s", __func__);
    *num_formats = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateSubpicture(
        VADriverContextP ctx,
        VAImageID image,
        VASubpictureID *subpicture   /* out */
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvDestroySubpicture(
        VADriverContextP ctx,
        VASubpictureID subpicture
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvSetSubpictureImage(
                VADriverContextP ctx,
                VASubpictureID subpicture,
                VAImageID image
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvSetSubpictureChromakey(
        VADriverContextP ctx,
        VASubpictureID subpicture,
        unsigned int chromakey_min,
        unsigned int chromakey_max,
        unsigned int chromakey_mask
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvSetSubpictureGlobalAlpha(
        VADriverContextP ctx,
        VASubpictureID subpicture,
        float global_alpha
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvAssociateSubpicture(
        VADriverContextP ctx,
        VASubpictureID subpicture,
        VASurfaceID *target_surfaces,
        int num_surfaces,
        short src_x, /* upper left offset in subpicture */
        short src_y,
        unsigned short src_width,
        unsigned short src_height,
        short dest_x, /* upper left offset in surface */
        short dest_y,
        unsigned short dest_width,
        unsigned short dest_height,
        /*
         * whether to enable chroma-keying or global-alpha
         * see VA_SUBPICTURE_XXX values
         */
        unsigned int flags
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvDeassociateSubpicture(
        VADriverContextP ctx,
        VASubpictureID subpicture,
        VASurfaceID *target_surfaces,
        int num_surfaces
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQueryDisplayAttributes(
        VADriverContextP ctx,
        VADisplayAttribute *attr_list,	/* out */
        int *num_attributes		/* out */
        )
{
    LOG("In %s", __func__);
    *num_attributes = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus nvGetDisplayAttributes(
        VADriverContextP ctx,
        VADisplayAttribute *attr_list,	/* in/out */
        int num_attributes
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvSetDisplayAttributes(
        VADriverContextP ctx,
                VADisplayAttribute *attr_list,
                int num_attributes
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQuerySurfaceAttributes(
        VADriverContextP    ctx,
	    VAConfigID          config,
	    VASurfaceAttrib    *attrib_list,
	    unsigned int       *num_attribs
	)
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVConfig *cfg = (NVConfig*) nvGetObjectPtr(drv, OBJECT_TYPE_CONFIG, config);

    if (cfg == NULL) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    /* Encode config surface attributes — GStreamer drops an element's caps
     * entirely if these are missing or if Max < Min, and Chromium drops the
     * profile with "Empty codec maximum resolution". */
    if (cfg->isEncode) {
        /* Profiles that can take both 8-bit and 10-bit input advertise both
         * pixel formats. Reporting only one (keyed off cfg->bitDepth) hid the
         * 8-bit path from clients that enumerate surface formats before
         * deciding what to feed a 10-bit-capable profile. */
        const bool dualDepth = cfg->profile == VAProfileHEVCMain10 ||
                               cfg->profile == VAProfileAV1Profile0;
        const int cnt = dualDepth ? 6 : 5;
        if (num_attribs != NULL) {
            *num_attribs = cnt;
        }
        if (attrib_list != NULL) {
            uint32_t maxWidth = 0, maxHeight = 0;
            nvenc_max_encode_dimensions(drv, cfg->profile, &maxWidth, &maxHeight);

            attrib_list[0].type = VASurfaceAttribMinWidth;
            attrib_list[0].flags = VA_SURFACE_ATTRIB_GETTABLE;
            attrib_list[0].value.type = VAGenericValueTypeInteger;
            attrib_list[0].value.value.i = 16;

            attrib_list[1].type = VASurfaceAttribMinHeight;
            attrib_list[1].flags = VA_SURFACE_ATTRIB_GETTABLE;
            attrib_list[1].value.type = VAGenericValueTypeInteger;
            attrib_list[1].value.value.i = 16;

            attrib_list[2].type = VASurfaceAttribMaxWidth;
            attrib_list[2].flags = VA_SURFACE_ATTRIB_GETTABLE;
            attrib_list[2].value.type = VAGenericValueTypeInteger;
            attrib_list[2].value.value.i = (int) maxWidth;

            attrib_list[3].type = VASurfaceAttribMaxHeight;
            attrib_list[3].flags = VA_SURFACE_ATTRIB_GETTABLE;
            attrib_list[3].value.type = VAGenericValueTypeInteger;
            attrib_list[3].value.value.i = (int) maxHeight;

            attrib_list[4].type = VASurfaceAttribPixelFormat;
            attrib_list[4].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
            attrib_list[4].value.type = VAGenericValueTypeInteger;
            attrib_list[4].value.value.i = (cfg->bitDepth > 8) ? VA_FOURCC_P010 : VA_FOURCC_NV12;

            if (dualDepth) {
                attrib_list[5].type = VASurfaceAttribPixelFormat;
                attrib_list[5].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
                attrib_list[5].value.type = VAGenericValueTypeInteger;
                attrib_list[5].value.value.i = (cfg->bitDepth > 8) ? VA_FOURCC_NV12 : VA_FOURCC_P010;
            }
        }
        return VA_STATUS_SUCCESS;
    }

    if (cfg->entrypoint == VAEntrypointVideoProc) {
        if (num_attribs != NULL) {
            *num_attribs = drv->supports16BitSurface ? 14 : 13;
        }

        if (attrib_list != NULL) {
            attrib_list[0].type = VASurfaceAttribMinWidth;
            attrib_list[0].flags = 0;
            attrib_list[0].value.type = VAGenericValueTypeInteger;
            attrib_list[0].value.value.i = 1;

            attrib_list[1].type = VASurfaceAttribMinHeight;
            attrib_list[1].flags = 0;
            attrib_list[1].value.type = VAGenericValueTypeInteger;
            attrib_list[1].value.value.i = 1;

            attrib_list[2].type = VASurfaceAttribMaxWidth;
            attrib_list[2].flags = 0;
            attrib_list[2].value.type = VAGenericValueTypeInteger;
            attrib_list[2].value.value.i = 16384;

            attrib_list[3].type = VASurfaceAttribMaxHeight;
            attrib_list[3].flags = 0;
            attrib_list[3].value.type = VAGenericValueTypeInteger;
            attrib_list[3].value.value.i = 16384;

            int attrib_idx = 4;
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_NV12;
            attrib_idx++;

            if (drv->supports16BitSurface) {
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P010;
                attrib_idx++;
            }

            const uint32_t rgbFormats[] = {
                VA_FOURCC_ARGB,
                VA_FOURCC_XRGB,
                VA_FOURCC_ABGR,
                VA_FOURCC_XBGR,
                VA_FOURCC_RGBA,
                VA_FOURCC_RGBX,
                VA_FOURCC_BGRA,
                VA_FOURCC_BGRX
            };
            for (uint32_t i = 0; i < ARRAY_SIZE(rgbFormats); i++) {
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = (int) rgbFormats[i];
                attrib_idx++;
            }
        }

        return VA_STATUS_SUCCESS;
    }

    //LOG("with %d (%d) %p %d", cfg->cudaCodec, cfg->bitDepth, attrib_list, *num_attribs);

    if (cfg->chromaFormat != cudaVideoChromaFormat_420 && cfg->chromaFormat != cudaVideoChromaFormat_444) {
        //TODO not sure what pixel formats are needed for 422 formats
        LOG("Unknown chroma format: %d", cfg->chromaFormat);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if ((cfg->chromaFormat == cudaVideoChromaFormat_444 || cfg->surfaceFormat == cudaVideoSurfaceFormat_YUV444_16Bit) && !drv->supports444Surface) {
        //TODO not sure what pixel formats are needed for 422 and 444 formats
        LOG("YUV444 surfaces not supported: %d", cfg->chromaFormat);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if (cfg->surfaceFormat == cudaVideoSurfaceFormat_P016 && !drv->supports16BitSurface) {
        //TODO not sure what pixel formats are needed for 422 and 444 formats
        LOG("16 bits surfaces not supported: %d", cfg->chromaFormat);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if (num_attribs != NULL) {
        int cnt = 4;
        if (cfg->chromaFormat == cudaVideoChromaFormat_444) {
            cnt += 1;
#if VA_CHECK_VERSION(1, 20, 0)
            cnt += 1;
#endif
        } else {
            cnt += 1;
            if (drv->supports16BitSurface) {
                cnt += 3;
            }
        }
        *num_attribs = cnt;
    }

    if (attrib_list != NULL) {
        CUVIDDECODECAPS videoDecodeCaps = {
            .eCodecType      = cfg->cudaCodec,
            .eChromaFormat   = cfg->chromaFormat,
            .nBitDepthMinus8 = cfg->bitDepth - 8
        };

        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK_CUDA_RESULT_RETURN(cv->cuvidGetDecoderCaps(&videoDecodeCaps), VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

        attrib_list[0].type = VASurfaceAttribMinWidth;
        attrib_list[0].flags = 0;
        attrib_list[0].value.type = VAGenericValueTypeInteger;
        attrib_list[0].value.value.i = videoDecodeCaps.nMinWidth;

        attrib_list[1].type = VASurfaceAttribMinHeight;
        attrib_list[1].flags = 0;
        attrib_list[1].value.type = VAGenericValueTypeInteger;
        attrib_list[1].value.value.i = videoDecodeCaps.nMinHeight < MIN_EXPORTABLE_SURFACE_HEIGHT
                                           ? MIN_EXPORTABLE_SURFACE_HEIGHT
                                           : (int) videoDecodeCaps.nMinHeight;

        attrib_list[2].type = VASurfaceAttribMaxWidth;
        attrib_list[2].flags = 0;
        attrib_list[2].value.type = VAGenericValueTypeInteger;
        attrib_list[2].value.value.i = videoDecodeCaps.nMaxWidth;

        attrib_list[3].type = VASurfaceAttribMaxHeight;
        attrib_list[3].flags = 0;
        attrib_list[3].value.type = VAGenericValueTypeInteger;
        attrib_list[3].value.value.i = videoDecodeCaps.nMaxHeight;

        //LOG("Returning constraints: width: %d - %d, height: %d - %d", attrib_list[0].value.value.i, attrib_list[2].value.value.i, attrib_list[1].value.value.i, attrib_list[3].value.value.i);

        int attrib_idx = 4;

        /* returning all the surfaces here probably isn't the best thing we could do
         * but we don't always have enough information to determine exactly which
         * pixel formats should be used (for instance, AV1 10-bit videos) */
        if (cfg->chromaFormat == cudaVideoChromaFormat_444) {
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_444P;
            attrib_idx += 1;
#if VA_CHECK_VERSION(1, 20, 0)
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_Q416;
            attrib_idx += 1;
#endif
        } else {
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_NV12;
            attrib_idx += 1;
            if (drv->supports16BitSurface) {
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P010;
                attrib_idx += 1;
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P012;
                attrib_idx += 1;
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P016;
                attrib_idx += 1;
            }
        }
    }

    return VA_STATUS_SUCCESS;
}

/* used by va trace */
static VAStatus nvBufferInfo(
           VADriverContextP ctx,      /* in */
           VABufferID buf_id,         /* in */
           VABufferType *type,        /* out */
           unsigned int *size,        /* out */
           unsigned int *num_elements /* out */
)
{
    LOG("In %s", __func__);
    *size=0;
    *num_elements=0;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvAcquireBufferHandle(
            VADriverContextP    ctx,
            VABufferID          buf_id,         /* in */
            VABufferInfo *      buf_info        /* in/out */
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvReleaseBufferHandle(
            VADriverContextP    ctx,
            VABufferID          buf_id          /* in */
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

//        /* lock/unlock surface for external access */
static VAStatus nvLockSurface(
        VADriverContextP ctx,
        VASurfaceID surface,
        unsigned int *fourcc, /* out  for follow argument */
        unsigned int *luma_stride,
        unsigned int *chroma_u_stride,
        unsigned int *chroma_v_stride,
        unsigned int *luma_offset,
        unsigned int *chroma_u_offset,
        unsigned int *chroma_v_offset,
        unsigned int *buffer_name, /* if it is not NULL, assign the low lever
                                    * surface buffer name
                                    */
        void **buffer /* if it is not NULL, map the surface buffer for
                       * CPU access
                       */
)
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvUnlockSurface(
        VADriverContextP ctx,
                VASurfaceID surface
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvCreateMFContext(
            VADriverContextP ctx,
            VAMFContextID *mfe_context    /* out */
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvMFAddContext(
            VADriverContextP ctx,
            VAMFContextID mf_context,
            VAContextID context
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvMFReleaseContext(
            VADriverContextP ctx,
            VAMFContextID mf_context,
            VAContextID context
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvMFSubmit(
            VADriverContextP ctx,
            VAMFContextID mf_context,
            VAContextID *contexts,
            int num_contexts
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus nvCreateBuffer2(
            VADriverContextP ctx,
            VAContextID context,                /* in */
            VABufferType type,                  /* in */
            unsigned int width,                 /* in */
            unsigned int height,                /* in */
            unsigned int *unit_size,            /* out */
            unsigned int *pitch,                /* out */
            VABufferID *buf_id                  /* out */
    )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQueryProcessingRate(
            VADriverContextP ctx,               /* in */
            VAConfigID config_id,               /* in */
            VAProcessingRateParameter *proc_buf,/* in */
            unsigned int *processing_rate	/* out */
        )
{
    LOG("In %s", __func__);
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvExportSurfaceHandle(
            VADriverContextP    ctx,
            VASurfaceID         surface_id,     /* in */
            uint32_t            mem_type,       /* in */
            uint32_t            flags,          /* in */
            void               *descriptor      /* out */
)
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    if ((mem_type & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) == 0) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    if ((flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) == 0) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    NVSurface *surface = (NVSurface*) nvGetObjectPtr(drv, OBJECT_TYPE_SURFACE, surface_id);
    if (surface == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    LOG("Exporting surface: %d (%p)", surface->pictureIdx, surface);

    atomic_store(&surface->exported, true);

    waitSurfaceResolved(surface);

    if (drv->cudaAvailable) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
    }

    if (!drv->backend->realiseSurface(drv, surface)) {
        LOG("Unable to export surface");
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    VADRMPRIMESurfaceDescriptor *ptr = (VADRMPRIMESurfaceDescriptor*) descriptor;

    drv->backend->fillExportDescriptor(drv, surface, ptr);

    // LOG("Exporting with w:%d h:%d o:%d p:%d m:%" PRIx64 " o:%d p:%d m:%" PRIx64, ptr->width, ptr->height, ptr->layers[0].offset[0],
    //                                                             ptr->layers[0].pitch[0], ptr->objects[0].drm_format_modifier,
    //                                                             ptr->layers[1].offset[0], ptr->layers[1].pitch[0],
    //                                                             ptr->objects[1].drm_format_modifier);

    if (drv->cudaAvailable) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvTerminate( VADriverContextP ctx )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    LOG("Terminating %p", ctx);

    if (drv->cudaAvailable) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    // A resolver thread that refuses to join leaves live objects behind. We
    // must NOT continue into the cleanup below: the thread still dereferences
    // drv->cudaContext, drv->backend, drv->images and the exporter's DRM FD, so
    // releaseExporter()/cuCtxDestroy()/free(drv) would be a use-after-free.
    // Abandoning the instance is the safe outcome; destroyContext() retries the
    // join so that reaching this is not a transient-drain accident. The cost is
    // that `instances` is not decremented, so the process eventually stops
    // being able to initialise a new driver instance.
    if (!deleteAllObjects(drv)) {
        LOG("Abandoning driver instance: a resolve thread did not shut down, "
            "%zu object(s) still live", (size_t) drv->objects.size);
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

        if (drv->videoProcModule != NULL) {
            CHECK_CUDA_RESULT(cu->cuModuleUnload(drv->videoProcModule));
            drv->videoProcModule = NULL;
            drv->nv12ToArgbKernel = NULL;
        }
        if (drv->videoProcModuleP010 != NULL) {
            CHECK_CUDA_RESULT(cu->cuModuleUnload(drv->videoProcModuleP010));
            drv->videoProcModuleP010 = NULL;
            drv->p010ToArgbKernel = NULL;
        }
        if (drv->videoProcYBuffer != 0) {
            CHECK_CUDA_RESULT(cu->cuMemFree(drv->videoProcYBuffer));
            drv->videoProcYBuffer = 0;
        }
        if (drv->videoProcUVBuffer != 0) {
            CHECK_CUDA_RESULT(cu->cuMemFree(drv->videoProcUVBuffer));
            drv->videoProcUVBuffer = 0;
        }
        if (drv->videoProcArgbBuffer != 0) {
            CHECK_CUDA_RESULT(cu->cuMemFree(drv->videoProcArgbBuffer));
            drv->videoProcArgbBuffer = 0;
        }

        drv->backend->releaseExporter(drv);

        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
    } else {
        deleteAllObjects(drv);
        /* Release the DRM backend if it was initialized for IPC mode */
        if (drv->backend != NULL) {
            drv->backend->destroyAllBackingImage(drv);
            drv->backend->releaseExporter(drv);
        }
    }

    free(drv->cpuVideoProcYBuffer);
    free(drv->cpuVideoProcUVBuffer);
    free(drv->cpuVideoProcArgbBuffer);
    drv->cpuVideoProcYBuffer = NULL;
    drv->cpuVideoProcUVBuffer = NULL;
    drv->cpuVideoProcArgbBuffer = NULL;
    drv->cpuVideoProcYBufferSize = 0;
    drv->cpuVideoProcUVBufferSize = 0;
    drv->cpuVideoProcArgbBufferSize = 0;

    pthread_mutex_lock(&concurrency_mutex);
    instances--;
    LOG("Now have %d (%d max) instances", instances, max_instances);
    pthread_mutex_unlock(&concurrency_mutex);

    nvStatsLog(drv, "final");

    if (drv->cudaAvailable && drv->cudaContext != NULL) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxDestroy(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
        drv->cudaContext = NULL;
    }

    free(drv);

    return VA_STATUS_SUCCESS;
}

extern const NVBackend DIRECT_BACKEND;
extern const NVBackend EGL_BACKEND;

#define VTABLE(func) .va ## func = &nv ## func
static const struct VADriverVTable vtable = {
    VTABLE(Terminate),
    VTABLE(QueryConfigProfiles),
    VTABLE(QueryConfigEntrypoints),
    VTABLE(QueryConfigAttributes),
    VTABLE(CreateConfig),
    VTABLE(DestroyConfig),
    VTABLE(GetConfigAttributes),
    VTABLE(CreateSurfaces),
    VTABLE(CreateSurfaces2),
    VTABLE(DestroySurfaces),
    VTABLE(CreateContext),
    VTABLE(DestroyContext),
    VTABLE(CreateBuffer),
    VTABLE(BufferSetNumElements),
    VTABLE(MapBuffer),
    VTABLE(UnmapBuffer),
    VTABLE(DestroyBuffer),
    VTABLE(BeginPicture),
    VTABLE(RenderPicture),
    VTABLE(EndPicture),
    VTABLE(SyncSurface),
    VTABLE(QuerySurfaceStatus),
    VTABLE(QuerySurfaceError),
    VTABLE(PutSurface),
    VTABLE(QueryImageFormats),
    VTABLE(CreateImage),
    VTABLE(DeriveImage),
    VTABLE(DestroyImage),
    VTABLE(SetImagePalette),
    VTABLE(GetImage),
    VTABLE(PutImage),
    VTABLE(QuerySubpictureFormats),
    VTABLE(CreateSubpicture),
    VTABLE(DestroySubpicture),
    VTABLE(SetSubpictureImage),
    VTABLE(SetSubpictureChromakey),
    VTABLE(SetSubpictureGlobalAlpha),
    VTABLE(AssociateSubpicture),
    VTABLE(DeassociateSubpicture),
    VTABLE(QueryDisplayAttributes),
    VTABLE(GetDisplayAttributes),
    VTABLE(SetDisplayAttributes),
    VTABLE(QuerySurfaceAttributes),
    VTABLE(BufferInfo),
    VTABLE(AcquireBufferHandle),
    VTABLE(ReleaseBufferHandle),
    VTABLE(LockSurface),
    VTABLE(UnlockSurface),
    VTABLE(CreateMFContext),
    VTABLE(MFAddContext),
    VTABLE(MFReleaseContext),
    VTABLE(MFSubmit),
    VTABLE(CreateBuffer2),
    VTABLE(QueryProcessingRate),
    VTABLE(ExportSurfaceHandle),
};

__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_0(VADriverContextP ctx) {
    LOG("Initialising NVIDIA VA-API Driver");

    //drm_state can be passed in with any display type, including X11. But if it's X11, we don't
    //want to use the fd as it'll likely be an Intel GPU, as NVIDIA doesn't support DRI3 at the moment
    bool isDrm = ctx->drm_state != NULL && ((struct drm_state*) ctx->drm_state)->fd > 0;
    int drmFd = (gpu == -1 && isDrm) ? ((struct drm_state*) ctx->drm_state)->fd : -1;

    //check if the drmFd is actually an nvidia one
    LOG("Got DRM FD: %d %d", isDrm, drmFd)
    if (drmFd != -1) {
        if (!isNvidiaDrmFd(drmFd, true)) {
            LOG("Passed in DRM FD does not belong to the NVIDIA driver, ignoring");
            drmFd = -1;
        } else if (!checkModesetParameterFromFd(drmFd)) {
            //we have an NVIDIA fd but no modeset (which means no DMA-BUF support)
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    }

    pthread_mutex_lock(&concurrency_mutex);
    LOG("Now have %d (%d max) instances", instances, max_instances);
    if (max_instances > 0 && instances >= max_instances) {
        pthread_mutex_unlock(&concurrency_mutex);
        return VA_STATUS_ERROR_HW_BUSY;
    }
    instances++;
    pthread_mutex_unlock(&concurrency_mutex);

    //check to make sure we initialised the CUDA functions correctly
    //If CUDA loaded but cuInit failed, we can still do encode-only via IPC
    if (cu == NULL) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    NVDriver *drv = (NVDriver*) calloc(1, sizeof(NVDriver));
    ctx->pDriverData = drv;

    drv->cu = cu;
    drv->cv = cv;
    drv->nv = nv;
    drv->nvencAvailable = (nv != NULL);
    drv->cudaAvailable = cudaInitSuccess;
    drv->useCorrectNV12Format = true;
    drv->cudaGpuId = gpu;
    //make sure that we want the default GPU, and that a DRM fd that we care about is passed in
    drv->drmFd = drmFd;
    drv->maxDetachedBackingImageBytes =
        parseEnvU64("NVD_MAX_DETACHED_BACKING_IMAGE_BYTES",
                    drv->cudaAvailable ? defaultMaxDetachedBackingImageBytes(drv->cudaGpuId)
                                       : DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES);
    drv->maxDetachedBackingImages =
        (uint32_t) parseEnvU64("NVD_MAX_DETACHED_BACKING_IMAGES", DEFAULT_MAX_DETACHED_BACKING_IMAGES);

    nvStatsInit(drv);

    if (backend == EGL) {
        LOG("Selecting EGL backend");
        drv->backend = &EGL_BACKEND;
    } else if (backend == DIRECT) {
        LOG("Selecting Direct backend");
        drv->backend = &DIRECT_BACKEND;
    }

    ctx->max_profiles = MAX_PROFILES;
    ctx->max_entrypoints = 2;
    ctx->max_attributes = 1;
    ctx->max_display_attributes = 1;
    ctx->max_image_formats = ARRAY_SIZE(formatsInfo) - 1;
    ctx->max_subpic_formats = 1;

    if (drv->cudaAvailable) {
        if (backend == DIRECT) {
            ctx->str_vendor = drv->nvencAvailable
                ? "VA-API NVDEC/NVENC driver [direct backend]"
                : "VA-API NVDEC driver [direct backend]";
        } else if (backend == EGL) {
            ctx->str_vendor = drv->nvencAvailable
                ? "VA-API NVDEC/NVENC driver [egl backend]"
                : "VA-API NVDEC driver [egl backend]";
        }
    } else {
        ctx->str_vendor = "VA-API NVENC driver [IPC encode-only]";
    }

    pthread_mutexattr_t attrib;
    pthread_mutexattr_init(&attrib);
    pthread_mutexattr_settype(&attrib, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&drv->objectCreationMutex, &attrib);
    pthread_mutex_init(&drv->imagesMutex, &attrib);
    pthread_mutex_init(&drv->exportMutex, NULL);

    if (drv->cudaAvailable) {
        /* Full CUDA path: init exporter and create CUDA context */
        if (!drv->backend->initExporter(drv)) {
            LOG("Exporter failed");
            free(drv);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }

        if (CHECK_CUDA_RESULT(cu->cuCtxCreate(&drv->cudaContext, CU_CTX_SCHED_BLOCKING_SYNC, drv->cudaGpuId))) {
            drv->backend->releaseExporter(drv);
            free(drv);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }

        nvQueryConfigProfiles2(ctx, drv->profiles, &drv->profileCount);

        // Nothing to decode or encode on this GPU: fail init so libva reports
        // the driver as unusable instead of loading one that advertises no
        // profiles (upstream #400).
        if (drv->profileCount == 0) {
            LOG("Hardware doesn't seem to support profiles, bailing out");
            CHECK_CUDA_RESULT(cu->cuCtxDestroy(drv->cudaContext));
            drv->backend->releaseExporter(drv);
            free(drv);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    } else {
        /* Encode-only IPC path: no CUDA context, no decode profiles.
         * Init the direct backend for GPU surface allocation via DRM.
         * This lets Steam render into our surfaces via OpenGL/EGL,
         * and we send the DMA-BUF fds to the 64-bit helper for encoding. */
        LOG("CUDA unavailable — encode-only mode, init DRM backend for surfaces");
        drv->cudaContext = NULL;

        if (backend == DIRECT && drv->backend->initExporter(drv)) {
            LOG("DRM backend initialized for surface allocation");
        } else {
            LOG("DRM backend init failed — surfaces will have no GPU backing");
        }

        /* No decode side to enumerate, so the profile list is purely what the
         * encoder can do. Probing here rather than lazily also means the one
         * IPC round trip to the helper happens at init, not in the middle of a
         * client's first vaQueryConfigEntrypoints call. */
        nvenc_probe_caps(drv);
        int p = 0;
        for (size_t i = 0; i < ARRAY_SIZE(encodeProfileCandidates); i++) {
            if (p >= MAX_PROFILES) {
                break;
            }
            if (nvenc_is_encode_profile_supported(drv, encodeProfileCandidates[i])) {
                drv->profiles[p++] = encodeProfileCandidates[i];
            }
        }
        drv->profileCount = p;
        LOG("Encode-only mode: advertising %d encode profile(s)", p);
    }

    *ctx->vtable = vtable;
    return VA_STATUS_SUCCESS;
}
