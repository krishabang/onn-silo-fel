// onn_silo_fel: Dolby Vision profile 7 FEL for Silo's built-in ExoPlayer
// on the onn 4K Pro.
//
// Derived from kushmint's onn_syncler_fel (ONN4k-SynclerPatchModule). Zygisk module, active only in
// the Plex package below. It replaces the JNI natives of android.media.MediaCodec and does what
// Kodi FEL's AndroidFEL.cpp does around the base layer decoder:
//   configure:        a video/dolby-vision HEVC profile on a non-dvhe Amlogic DV decoder (the box hides
//                     every DV profile, so ExoPlayer takes the first DV decoder: dav1, the AV1 one)
//                     -> swapped to c2.amlogic.dolby-vision.dvhe.decoder (as Kodi FEL item 4)
//                     video/dolby-vision with profile DvheDtb (P7) -> profile DvheSt (8.1, as Kodi on jarvis2)
//   first AU:         dvfp_probe -> dvfp_open(FEL) (or CONVERT for MEL / no module)
//   every AU:         dvfp_filter -> queue the result -> dvfp_commit(pts) / dvfp_drop
//   flush:            dvfp_flush;  stop / reset / release: dvfp_close
// libdvfelplay (the released build) is read from the module dir before specialization and loaded from a memfd.
//
// GPL-2.0-or-later (it drives libdvfelplay, GPL-2.0-or-later).

#include <sys/system_properties.h>
#include <android/dlext.h>
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <vector>

#include "zygisk.hpp"

#define TAG "SiloFEL"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

// Silo (org.siloserver.silo).
static const char* const kTargetPackages[] = {"org.siloserver.silo"};
static const char* kLibName = "libdvfelplay.so";

// ---- libdvfelplay API (include/dvfelplay.h, API version 1), resolved with dlsym ----
struct dvfp;
struct dvfp_rpu_info
{
  int has_rpu;
  int profile;
  int el_type;
  int has_el;
};
enum
{
  DVFP_EL_NONE = 0,
  DVFP_EL_MEL = 1,
  DVFP_EL_FEL = 2
};
enum
{
  DVFP_MODE_CONVERT = 0,
  DVFP_MODE_FEL = 1
};
struct dvfp_stats
{
  uint64_t composed, mapped_only, passthrough, no_el_skipped, el_decoded, el_inputs, el_outputs,
      el_overflow, no_crc_match, stale;
  double gpu_ms_avg, gpu_ms_max;
};

static struct
{
  int (*api_version)(void);
  const char* (*version)(void);
  int (*available)(void);
  const char* (*module_version)(char*, size_t);
  int (*probe)(const uint8_t*, size_t, dvfp_rpu_info*);
  dvfp* (*open)(int, int, int);
  void (*close)(dvfp*);
  int (*filter)(dvfp*, const uint8_t*, size_t, const uint8_t**, size_t*);
  void (*commit)(dvfp*, int64_t);
  void (*drop)(dvfp*);
  void (*flush)(dvfp*);
  void (*get_stats)(const dvfp*, dvfp_stats*);
} F;
static bool g_libOk = false;

// MediaCodecInfo.CodecProfileLevel
static const int kDvheDtb = 0x80; // profile 7
static const int kDvheSt = 0x100; // profile 8
static const int kBufferFlagCodecConfig = 2;
static const char* kHevcDecoder = "c2.amlogic.hevc.decoder";
static const char* kDvheDecoder = "c2.amlogic.dolby-vision.dvhe.decoder";
static const char* kAmlDvPrefix = "c2.amlogic.dolby-vision.";

// MediaCodecInfo.CodecProfileLevel Dolby Vision profiles carried in HEVC (dvhe/dvh1):
// DvheDer 0x4, DvheDen 0x8, DvheDtr 0x10, DvheStn 0x20 (P5), DvheDth 0x40, DvheDtb 0x80 (P7), DvheSt 0x100 (P8)
static bool isHevcDvProfile(int p)
{
  return p == 0x4 || p == 0x8 || p == 0x10 || p == 0x20 || p == 0x40 || p == 0x80 || p == 0x100;
}

static bool g_diagProbe = false; // Silo only: log what video/hevc streams contain, change nothing

// ---- per MediaCodec state ----
struct CodecState
{
  jweak ref = nullptr;
  std::mutex lock;
  bool candidate = false; // configured as DV P7 with a surface, FEL library usable
  int width = 0, height = 0;
  int probes = 0;
  bool decided = false; // probed: handle opened or passthrough chosen
  bool probeOnly = false; // Silo diagnostic only
  bool diagDone = false;
  int diagProbes = 0;
  dvfp* h = nullptr;
  uint64_t queued = 0, filtered = 0, shrunk_bytes = 0, too_big = 0, drops = 0;
  dvfp_stats prevStats{}; // Silo diagnostic: counters at the previous log
  int irapLogs = 0, statLogs = 0, noElLogs = 0, ptsLogs = 0, dupLogs = 0;
  int64_t lastPts = 0;
  bool havePts = false;
  int64_t lastIrapPts = 0; bool haveIrap = false, raslDropping = false; int raslLogs = 0; int dropMode = 0;
  int raslDrops = 0; bool dropRasl = false; unsigned propTick = 0;
  int64_t uniq[64]; int uniqN = 0, uniqPos = 0; int uniqFixes = 0;
  int64_t ptsRing[256] = {0};
  int ringPos = 0, ringN = 0;
  // from native_setup / native_setCallback, for the P8 decoder swap
  std::string name;
  bool setupKnown = false, nameIsType = false;
  jint pid = -1, uid = -1;
  jobject callback = nullptr; // global ref
};

static std::mutex g_mapLock;
static std::vector<CodecState*> g_states;

static CodecState* findState(JNIEnv* env, jobject thiz, bool create)
{
  std::lock_guard<std::mutex> g(g_mapLock);
  for (CodecState* s : g_states)
    if (env->IsSameObject(s->ref, thiz))
      return s;
  if (!create)
    return nullptr;
  CodecState* s = new CodecState();
  s->ref = env->NewWeakGlobalRef(thiz);
  g_states.push_back(s);
  return s;
}

static void dropState(JNIEnv* env, jobject thiz)
{
  std::lock_guard<std::mutex> g(g_mapLock);
  for (size_t i = 0; i < g_states.size(); i++)
  {
    if (env->IsSameObject(g_states[i]->ref, thiz))
    {
      env->DeleteWeakGlobalRef(g_states[i]->ref);
      if (g_states[i]->callback)
        env->DeleteGlobalRef(g_states[i]->callback);
      delete g_states[i];
      g_states.erase(g_states.begin() + i);
      return;
    }
  }
}

static void closeHandleLocked(CodecState* s, const char* why)
{
  if (s->h)
  {
    dvfp_stats st{};
    F.get_stats(s->h, &st);
    LOGI("close (%s): queued %llu filtered %llu shrunk %llu B too_big %llu drops %llu | composed %llu "
         "mapped_only %llu passthrough %llu el_in %llu el_out %llu el_decoded %llu overflow %llu "
         "no_crc %llu stale %llu",
         why, (unsigned long long)s->queued, (unsigned long long)s->filtered,
         (unsigned long long)s->shrunk_bytes, (unsigned long long)s->too_big,
         (unsigned long long)s->drops, (unsigned long long)st.composed,
         (unsigned long long)st.mapped_only, (unsigned long long)st.passthrough,
         (unsigned long long)st.el_inputs, (unsigned long long)st.el_outputs,
         (unsigned long long)st.el_decoded, (unsigned long long)st.el_overflow,
         (unsigned long long)st.no_crc_match, (unsigned long long)st.stale);
    F.close(s->h);
    s->h = nullptr;
  }
  s->decided = false;
  s->probes = 0;
  s->queued = s->filtered = s->shrunk_bytes = s->too_big = s->drops = 0;
  s->prevStats = dvfp_stats{};
  s->irapLogs = s->statLogs = s->noElLogs = s->ptsLogs = s->dupLogs = 0;
  s->havePts = false;
  s->uniqN = 0; s->uniqPos = 0; s->uniqFixes = 0;
  s->raslDrops = 0; s->dropRasl = false; s->haveIrap = false; s->raslDropping = false; s->raslLogs = 0; s->dropMode = 0; s->propTick = 0;
  s->ringPos = s->ringN = 0;
}

// ---- original natives ----
static void (*o_setup)(JNIEnv*, jobject, jstring, jboolean, jboolean, jint, jint);
static void (*o_setCallback)(JNIEnv*, jobject, jobject);
static void (*o_configure)(JNIEnv*, jobject, jobjectArray, jobjectArray, jobject, jobject, jobject, jint);
static void (*o_queueInputBuffer)(JNIEnv*, jobject, jint, jint, jint, jlong, jint);
static jobject (*o_getBuffer)(JNIEnv*, jobject, jboolean, jint);
static void (*o_flush)(JNIEnv*, jobject);
static void (*o_stop)(JNIEnv*, jobject);
static void (*o_reset)(JNIEnv*, jobject);
static void (*o_release)(JNIEnv*, jobject);

static std::string jstr(JNIEnv* env, jstring s)
{
  if (!s)
    return {};
  const char* c = env->GetStringUTFChars(s, nullptr);
  std::string r = c ? c : "";
  if (c)
    env->ReleaseStringUTFChars(s, c);
  return r;
}

static bool intValue(JNIEnv* env, jobject o, int* out)
{
  if (!o)
    return false;
  jclass ic = env->FindClass("java/lang/Integer");
  bool ok = env->IsInstanceOf(o, ic);
  if (ok)
  {
    jmethodID iv = env->GetMethodID(ic, "intValue", "()I");
    *out = env->CallIntMethod(o, iv);
  }
  env->DeleteLocalRef(ic);
  return ok;
}

static jobject newInteger(JNIEnv* env, int v)
{
  jclass ic = env->FindClass("java/lang/Integer");
  jmethodID vo = env->GetStaticMethodID(ic, "valueOf", "(I)Ljava/lang/Integer;");
  jobject r = env->CallStaticObjectMethod(ic, vo, v);
  env->DeleteLocalRef(ic);
  return r;
}

static void h_setup(JNIEnv* env, jobject thiz, jstring name, jboolean nameIsType, jboolean encoder,
                    jint pid, jint uid)
{
  o_setup(env, thiz, name, nameIsType, encoder, pid, uid);
  if (env->ExceptionCheck() || encoder)
    return;
  std::string n = jstr(env, name);
  if (n.rfind("video/", 0) != 0 && n.find("amlogic") == std::string::npos)
    return; // only video decoders by name/type are of interest
  CodecState* s = findState(env, thiz, true);
  std::lock_guard<std::mutex> g(s->lock);
  s->name = n;
  s->nameIsType = nameIsType;
  s->pid = pid;
  s->uid = uid;
  s->setupKnown = true;
}

static void h_setCallback(JNIEnv* env, jobject thiz, jobject cb)
{
  o_setCallback(env, thiz, cb);
  if (env->ExceptionCheck())
    return;
  CodecState* s = findState(env, thiz, false);
  if (!s)
    return;
  std::lock_guard<std::mutex> g(s->lock);
  if (s->callback)
    env->DeleteGlobalRef(s->callback);
  s->callback = cb ? env->NewGlobalRef(cb) : nullptr;
}

// Swap the codec for the dvhe decoder before configure. Used when (a) ExoPlayer gives a DV profile 8 stream to
// the plain HEVC decoder because the display reports no Dolby Vision (LLDV: HDR10 only), so the DV core would
// be off (as Kodi FEL item 6 on jarvis2), and (b) ExoPlayer picked another Amlogic DV decoder (dav1/dvav) for
// an HEVC DV stream, because on the onn no DV decoder advertises any profile. Returns true when swapped.
static bool swapToDvhe(JNIEnv* env, jobject thiz, CodecState* s)
{
  o_release(env, thiz);
  if (env->ExceptionCheck())
  {
    env->ExceptionClear();
    LOGE("P8 swap: release failed");
    return false;
  }
  jstring dv = env->NewStringUTF(kDvheDecoder);
  o_setup(env, thiz, dv, JNI_FALSE, JNI_FALSE, s->pid, s->uid);
  env->DeleteLocalRef(dv);
  if (env->ExceptionCheck())
  {
    env->ExceptionClear();
    LOGE("P8 swap: %s setup failed, back to %s", kDvheDecoder, s->name.c_str());
    jstring orig = env->NewStringUTF(s->name.c_str());
    o_setup(env, thiz, orig, s->nameIsType, JNI_FALSE, s->pid, s->uid);
    env->DeleteLocalRef(orig);
    if (s->callback && !env->ExceptionCheck())
      o_setCallback(env, thiz, s->callback);
    return false;
  }
  if (s->callback)
    o_setCallback(env, thiz, s->callback);
  if (env->ExceptionCheck())
  {
    env->ExceptionClear();
    LOGE("P8 swap: setCallback failed");
  }
  s->name = kDvheDecoder;
  s->nameIsType = false;
  return true;
}

static void h_configure(JNIEnv* env, jobject thiz, jobjectArray keys, jobjectArray values,
                        jobject surface, jobject crypto, jobject descrambler, jint flags)
{
  std::string mime;
  int profile = -1, width = 0, height = 0, profileIdx = -1, mimeIdx = -1;
  jsize n = keys ? env->GetArrayLength(keys) : 0;
  for (jsize i = 0; i < n; i++)
  {
    jstring k = (jstring)env->GetObjectArrayElement(keys, i);
    std::string key = jstr(env, k);
    env->DeleteLocalRef(k);
    jobject v = env->GetObjectArrayElement(values, i);
    if (key == "mime" && v)
    {
      mime = jstr(env, (jstring)v);
      mimeIdx = i;
    }
    else if (key == "profile")
    {
      intValue(env, v, &profile);
      profileIdx = i;
    }
    else if (key == "width")
      intValue(env, v, &width);
    else if (key == "height")
      intValue(env, v, &height);
    if (v)
      env->DeleteLocalRef(v);
  }

  bool encoder = (flags & 1) != 0; // CONFIGURE_FLAG_ENCODE
  if (g_diagProbe && g_libOk && !encoder && (mime == "video/hevc" || mime == "video/dolby-vision") && surface && !crypto && width >= 1280)
  {
    CodecState* ds = findState(env, thiz, true);
    std::lock_guard<std::mutex> dg(ds->lock);
    ds->probeOnly = true;
    ds->diagDone = false;
    ds->diagProbes = 0;
    LOGI("diag: video/hevc profile 0x%x %dx%d, probing the first access units, nothing is changed",
         profile, width, height);
  }
  if (g_libOk && !encoder && mime == "video/hevc" && profile == kDvheSt && surface && !crypto &&
      mimeIdx >= 0)
  {
    CodecState* s = findState(env, thiz, false);
    bool swapped = false;
    if (s)
    {
      std::lock_guard<std::mutex> g(s->lock);
      if (s->setupKnown && s->name == kHevcDecoder)
        swapped = swapToDvhe(env, thiz, s);
    }
    LOGI("configure video/hevc with DV profile 8 (%dx%d): %s", width, height,
         swapped ? "swapped to the dvhe decoder" : "swap not possible, HDR10 base layer");
    if (swapped)
    {
      jstring dvMime = env->NewStringUTF("video/dolby-vision");
      env->SetObjectArrayElement(values, mimeIdx, dvMime);
      env->DeleteLocalRef(dvMime);
      mime = "video/dolby-vision";
    }
    o_configure(env, thiz, keys, values, surface, crypto, descrambler, flags);
    return;
  }
  if (mime == "video/dolby-vision" && !encoder)
  {
    CodecState* s = findState(env, thiz, true);
    std::lock_guard<std::mutex> g(s->lock);
    closeHandleLocked(s, "reconfigure");
    if (g_libOk && isHevcDvProfile(profile) && surface && !crypto && s->setupKnown &&
        s->name != kDvheDecoder && s->name.rfind(kAmlDvPrefix, 0) == 0 &&
        s->name.find(".secure") == std::string::npos)
    {
      std::string was = s->name;
      bool swapped = swapToDvhe(env, thiz, s);
      LOGI("configure video/dolby-vision profile 0x%x on %s: %s", profile, was.c_str(),
           swapped ? "swapped to the dvhe decoder" : "swap failed, left as is");
    }
    s->width = width;
    s->height = height;
    // Silo tags P7 files as profile 8 before MediaCodec; let the stream probe decide (P8 falls through to passthrough)
    bool silo8 = g_diagProbe && profile == kDvheSt && width >= 1280;
    s->candidate = g_libOk && (profile == kDvheDtb || silo8) && surface && !crypto;
    if (silo8 && s->candidate)
      LOGI("Silo: profile 8 configure, probing the stream for a P7 FEL layer");
    LOGI("configure %s profile 0x%x %dx%d surface %d crypto %d -> %s", mime.c_str(), profile, width,
         height, surface != nullptr, crypto != nullptr,
         s->candidate ? "P7: FEL/convert path, profile -> DvheSt" : "untouched");
    if (s->candidate && profileIdx >= 0)
    {
      jobject p = newInteger(env, kDvheSt);
      env->SetObjectArrayElement(values, profileIdx, p);
      env->DeleteLocalRef(p);
    }
  }
  else if (!mime.empty() && mime.rfind("video/", 0) == 0)
  {
    LOGI("configure %s profile 0x%x %dx%d: not DV, untouched", mime.c_str(), profile, width, height);
  }
  o_configure(env, thiz, keys, values, surface, crypto, descrambler, flags);
}

// first access units: decide FEL / convert / passthrough
static void decideLocked(CodecState* s, const uint8_t* data, size_t size)
{
  dvfp_rpu_info info{};
  if (F.probe(data, size, &info) != 0 || !info.has_rpu)
  {
    if (++s->probes >= 30)
    {
      LOGW("no RPU in the first %d access units: passthrough", s->probes);
      s->decided = true;
    }
    return;
  }
  s->decided = true;
  LOGI("probe: profile %d el_type %d has_el %d (after %d tries)", info.profile, info.el_type,
       info.has_el, s->probes + 1);
  if (info.profile != 7)
  {
    LOGI("not profile 7: passthrough");
    return;
  }
  if (info.el_type == DVFP_EL_FEL && F.available() == 1)
  {
    s->h = F.open(s->width, s->height, DVFP_MODE_FEL);
    if (s->h)
    {
      char mv[64];
      LOGI("FEL on: %dx%d, libdvfelplay %s, dvfel %s", s->width, s->height, F.version(),
           F.module_version(mv, sizeof mv));
      return;
    }
    LOGW("dvfp_open FEL failed, converting to 8.1 instead");
  }
  else
  {
    LOGI("%s: converting to 8.1", info.el_type == DVFP_EL_FEL ? "FEL but dvfel unavailable" : "MEL");
  }
  s->h = F.open(s->width, s->height, DVFP_MODE_CONVERT);
  if (!s->h)
    LOGE("dvfp_open CONVERT failed: passthrough (raw P7 RPU)");
}

// ---- Silo diagnostic: report what a video/hevc stream contains (read-only, nothing is modified) ----
static void diagProbeLocked(JNIEnv* env, jobject thiz, CodecState* s, jint index, jint offset, jint size)
{
  jobject bb = o_getBuffer(env, thiz, JNI_TRUE, index);
  if (env->ExceptionCheck())
  {
    env->ExceptionClear();
    return;
  }
  if (!bb)
    return;
  uint8_t* base = (uint8_t*)env->GetDirectBufferAddress(bb);
  jlong cap = env->GetDirectBufferCapacity(bb);
  env->DeleteLocalRef(bb);
  if (!base || offset < 0 || (jlong)offset + size > cap)
    return;
  const uint8_t* d = base + offset;
  int cnt[64] = {0};
  bool startCodes = false;
  for (jint i = 0; i + 3 < size; i++)
  {
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)
    {
      startCodes = true;
      cnt[(d[i + 3] >> 1) & 0x3F]++;
      i += 3;
    }
  }
  std::string nals;
  for (int t = 0; t < 64; t++)
    if (cnt[t])
      nals += "t" + std::to_string(t) + "x" + std::to_string(cnt[t]) + " ";
  static const char* hex = "0123456789abcdef";
  std::string head;
  for (jint i = 0; i < 8 && i < size; i++)
  {
    head += hex[d[i] >> 4];
    head += hex[d[i] & 15];
    head += ' ';
  }
  dvfp_rpu_info info{};
  int rc = F.probe(d, (size_t)size, &info);
  s->diagProbes++;
  LOGI("diag AU %d (%d B, %s): head %s| nals %s| probe rc %d has_rpu %d profile %d el_type %d has_el %d",
       s->diagProbes, size, startCodes ? "annexb" : "no start codes", head.c_str(), nals.c_str(), rc,
       (int)info.has_rpu, (int)info.profile, (int)info.el_type, (int)info.has_el);
  if (s->diagProbes >= 6)
    s->diagDone = true;
}

static void h_queueInputBuffer(JNIEnv* env, jobject thiz, jint index, jint offset, jint size,
                               jlong ptsUs, jint flags)
{
  CodecState* s = findState(env, thiz, false);
  if (s && s->probeOnly && !s->diagDone && size > 0 && !(flags & kBufferFlagCodecConfig))
  {
    std::lock_guard<std::mutex> dg(s->lock);
    if (!s->diagDone)
      diagProbeLocked(env, thiz, s, index, offset, size);
  }
  if (!s || !s->candidate || size <= 0 || (flags & kBufferFlagCodecConfig))
  {
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  std::lock_guard<std::mutex> g(s->lock);
  jobject bb = o_getBuffer(env, thiz, JNI_TRUE, index);
  if (env->ExceptionCheck() || !bb)
  {
    env->ExceptionClear();
    LOGW("getBuffer(%d) failed", index);
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  uint8_t* base = (uint8_t*)env->GetDirectBufferAddress(bb);
  jlong cap = env->GetDirectBufferCapacity(bb);
  env->DeleteLocalRef(bb);
  if (!base || offset < 0 || (jlong)offset + size > cap)
  {
    LOGW("bad buffer %p cap %lld off %d size %d", base, (long long)cap, offset, size);
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  uint8_t* data = base + offset;

  if (!s->decided)
    decideLocked(s, data, size);
  if (!s->h)
  {
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }

  // diagnostic: debug.silofel.drop_rasl=1 skips RASL leading pictures
  if ((s->propTick++ % 30) == 0)
  {
    char v[PROP_VALUE_MAX] = {0};
    __system_property_get("debug.silofel.drop_rasl", v);
    // default 2 (segment-start leading pictures only); property 0 = off, 1 = all RASL
    int mode = v[0] == '0' ? 0 : (v[0] == '1' ? 1 : 2);
    if (mode != s->dropMode)
      LOGI("drop_rasl mode now %d", mode);
    s->dropMode = mode;
    s->dropRasl = mode != 0;
  }
  if (s->dropRasl)
  {
    int vt = -1;
    jint lim = size < 2048 ? size : 2048;
    for (jint i = 0; i + 3 < lim; i++)
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
      {
        int t = (data[i + 3] >> 1) & 0x3F;
        if (t < 32) { vt = t; break; }
        i += 3;
      }
    bool rasl = (vt == 8 || vt == 9);
    bool drop = false;
    if (vt >= 16 && vt <= 21)
    {
      s->lastIrapPts = ptsUs;
      s->haveIrap = true;
      s->raslDropping = false;
    }
    else if (rasl)
    {
      if (s->dropMode == 1)
        drop = true;
      else
      {
        if (!s->raslDropping && s->haveIrap)
        {
          int64_t d = ptsUs - s->lastIrapPts;
          bool collide = d <= 5000 && d >= -5000;
          if (s->raslLogs++ < 12)
            LOGI("drop_rasl: first RASL pts %lld vs CRA %lld delta %lld us -> %s", (long long)ptsUs,
                 (long long)s->lastIrapPts, (long long)d, collide ? "DROP" : "keep");
          s->raslDropping = collide;
        }
        drop = s->raslDropping;
      }
    }
    else if (vt >= 0)
      s->raslDropping = false;
    if (drop)
    {
      s->raslDrops++;
      o_queueInputBuffer(env, thiz, index, offset, 0, ptsUs, flags);
      return;
    }
  }
  // make every picture's pts unique (segment starts can repeat a pts); the
  // library pairs base and EL pictures by pts, so a repeat can mispair them
  {
    bool again = true;
    int fixed = 0;
    while (again && fixed < 32)
    {
      again = false;
      for (int i = 0; i < s->uniqN; i++)
        if (s->uniq[i] == ptsUs) { ptsUs += 1000; fixed++; again = true; break; }
    }
    if (fixed && s->uniqFixes++ < 40)
      LOGI("uniq: pts bumped by %d ms (fixes %d)", fixed, s->uniqFixes);
    s->uniq[s->uniqPos] = ptsUs;
    s->uniqPos = (s->uniqPos + 1) % 64;
    if (s->uniqN < 64) s->uniqN++;
  }
  const uint8_t* out = nullptr;
  size_t outSize = 0;
  if (F.filter(s->h, data, size, &out, &outSize) != 0 || !out || !outSize)
  {
    F.drop(s->h);
    s->drops++;
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  if ((jlong)offset + (jlong)outSize > cap)
  {
    // never seen; the filtered AU (EL removed) is smaller than the input
    s->too_big++;
    F.drop(s->h);
    LOGW("filtered AU %zu B > capacity %lld: queued unfiltered", outSize, (long long)cap - offset);
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  if (out != data)
    memmove(data, out, outSize);
  o_queueInputBuffer(env, thiz, index, offset, (jint)outSize, ptsUs, flags);
  if (env->ExceptionCheck())
  {
    F.drop(s->h);
    s->drops++;
    return; // the exception goes to the caller
  }
  F.commit(s->h, ptsUs);
  s->queued++;
  s->filtered++;
  if ((size_t)size > outSize)
    s->shrunk_bytes += size - outSize;
  if (s->queued == 1 || s->queued % 2400 == 0)
    LOGI("queued %llu (AU %d -> %zu B, pts %lld)", (unsigned long long)s->queued, size, outSize,
         (long long)ptsUs);
}

static void h_flush(JNIEnv* env, jobject thiz)
{
  CodecState* s = findState(env, thiz, false);
  if (s)
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->h)
    {
      LOGI("flush (queued %llu)", (unsigned long long)s->queued);
      F.flush(s->h);
    }
  }
  o_flush(env, thiz);
}

static void closeFor(JNIEnv* env, jobject thiz, const char* why, bool forget)
{
  CodecState* s = findState(env, thiz, false);
  if (!s)
    return;
  {
    std::lock_guard<std::mutex> g(s->lock);
    closeHandleLocked(s, why);
    s->candidate = false;
  }
  if (forget)
    dropState(env, thiz);
}

static void h_stop(JNIEnv* env, jobject thiz)
{
  o_stop(env, thiz); // decoder first: no more output into the FEL path
  closeFor(env, thiz, "stop", false);
}

static void h_reset(JNIEnv* env, jobject thiz)
{
  o_reset(env, thiz);
  closeFor(env, thiz, "reset", false);
}

static void h_release(JNIEnv* env, jobject thiz)
{
  o_release(env, thiz);
  closeFor(env, thiz, "release", true);
}

// ---- library loading ----
static std::vector<uint8_t> g_libBytes;

static bool readLib(int dirfd)
{
  int fd = openat(dirfd, kLibName, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return false;
  struct stat st;
  bool ok = fstat(fd, &st) == 0 && st.st_size > 0;
  if (ok)
  {
    g_libBytes.resize(st.st_size);
    size_t got = 0;
    while (got < g_libBytes.size())
    {
      ssize_t r = read(fd, g_libBytes.data() + got, g_libBytes.size() - got);
      if (r <= 0)
        break;
      got += r;
    }
    ok = got == g_libBytes.size();
  }
  close(fd);
  if (!ok)
    g_libBytes.clear();
  return ok;
}

template <typename T>
static bool sym(void* h, const char* name, T* out)
{
  *out = (T)dlsym(h, name);
  if (!*out)
    LOGE("missing %s", name);
  return *out != nullptr;
}

static bool loadLib()
{
  if (g_libBytes.empty())
  {
    LOGE("%s not read from the module dir", kLibName);
    return false;
  }
  int mfd = (int)syscall(__NR_memfd_create, kLibName, 1 /* MFD_CLOEXEC */);
  if (mfd < 0)
  {
    LOGE("memfd_create failed");
    return false;
  }
  size_t done = 0;
  while (done < g_libBytes.size())
  {
    ssize_t w = write(mfd, g_libBytes.data() + done, g_libBytes.size() - done);
    if (w <= 0)
      break;
    done += w;
  }
  std::vector<uint8_t>().swap(g_libBytes);
  android_dlextinfo ext{};
  ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
  ext.library_fd = mfd;
  void* h = android_dlopen_ext(kLibName, RTLD_NOW, &ext);
  close(mfd);
  if (!h)
  {
    LOGE("dlopen %s: %s", kLibName, dlerror());
    return false;
  }
  bool ok = sym(h, "dvfp_api_version", &F.api_version) && sym(h, "dvfp_version", &F.version) &&
            sym(h, "dvfp_available", &F.available) &&
            sym(h, "dvfp_module_version", &F.module_version) && sym(h, "dvfp_probe", &F.probe) &&
            sym(h, "dvfp_open", &F.open) && sym(h, "dvfp_close", &F.close) &&
            sym(h, "dvfp_filter", &F.filter) && sym(h, "dvfp_commit", &F.commit) &&
            sym(h, "dvfp_drop", &F.drop) && sym(h, "dvfp_flush", &F.flush) &&
            sym(h, "dvfp_get_stats", &F.get_stats);
  if (ok && F.api_version() != 1)
  {
    LOGE("libdvfelplay API %d, need 1", F.api_version());
    ok = false;
  }
  if (ok)
  {
    char mv[64];
    LOGI("libdvfelplay %s loaded, dvfel module '%s', available %d", F.version(),
         F.module_version(mv, sizeof mv), F.available());
  }
  return ok;
}

// ---- Silo: report native Profile 7 on the dvhe decoders (MediaCodecList.getCodecCapabilities) ----
static bool g_spoofCaps = false;
static jobject (*o_getCodecCapabilities)(JNIEnv*, jclass, jint, jstring) = nullptr;

static jobject h_getCodecCapabilities(JNIEnv* env, jclass clazz, jint index, jstring type)
{
  jobject caps = o_getCodecCapabilities(env, clazz, index, type);
  if (!g_spoofCaps || !caps || !type || env->ExceptionCheck())
    return caps;
  std::string mime = jstr(env, type);
  if (mime == "video/hevc")
  {
    jclass capsCls = env->GetObjectClass(caps);
    jfieldID fMax = env->GetFieldID(capsCls, "mMaxSupportedInstances", "I");
    if (fMax)
    {
      jint cur = env->GetIntField(caps, fMax);
      if (cur < 2)
      {
        env->SetIntField(caps, fMax, 2);
        LOGI("cap spoof: bumped video/hevc mMaxSupportedInstances %d -> 2", cur);
      }
    }
    else
      env->ExceptionClear();
    return caps;
  }
  if (mime != "video/dolby-vision")
    return caps;
  jmethodID mName = env->GetStaticMethodID(clazz, "getCodecName", "(I)Ljava/lang/String;");
  if (!mName) { env->ExceptionClear(); return caps; }
  jstring jn = (jstring)env->CallStaticObjectMethod(clazz, mName, index);
  if (env->ExceptionCheck() || !jn) { env->ExceptionClear(); return caps; }
  std::string codec = jstr(env, jn);
  env->DeleteLocalRef(jn);
  if (codec.find("dvhe") == std::string::npos)
    return caps;
  jclass capsCls = env->GetObjectClass(caps);
  jfieldID fPL = env->GetFieldID(capsCls, "profileLevels", "[Landroid/media/MediaCodecInfo$CodecProfileLevel;");
  jclass plCls = env->FindClass("android/media/MediaCodecInfo$CodecProfileLevel");
  if (!fPL || !plCls) { env->ExceptionClear(); return caps; }
  jfieldID fP = env->GetFieldID(plCls, "profile", "I");
  jfieldID fL = env->GetFieldID(plCls, "level", "I");
  jmethodID ctor = env->GetMethodID(plCls, "<init>", "()V");
  if (!fP || !fL || !ctor) { env->ExceptionClear(); return caps; }
  jobjectArray old = (jobjectArray)env->GetObjectField(caps, fPL);
  jsize n = old ? env->GetArrayLength(old) : 0;
  bool hasP7 = false, hasP8 = false;
  jint lvl = 0;
  for (jsize i = 0; i < n; i++)
  {
    jobject e = env->GetObjectArrayElement(old, i);
    jint pr = env->GetIntField(e, fP), lv = env->GetIntField(e, fL);
    if (pr == kDvheDtb) hasP7 = true;
    if (pr == kDvheSt) { hasP8 = true; if (lv > lvl) lvl = lv; }
    env->DeleteLocalRef(e);
  }
  if (hasP7 || !hasP8)
    return caps;
  jobjectArray neu = env->NewObjectArray(n + 1, plCls, nullptr);
  if (!neu) { env->ExceptionClear(); return caps; }
  for (jsize i = 0; i < n; i++)
  {
    jobject e = env->GetObjectArrayElement(old, i);
    env->SetObjectArrayElement(neu, i, e);
    env->DeleteLocalRef(e);
  }
  jobject add = env->NewObject(plCls, ctor);
  if (!add) { env->ExceptionClear(); return caps; }
  env->SetIntField(add, fP, kDvheDtb);
  env->SetIntField(add, fL, lvl);
  env->SetObjectArrayElement(neu, n, add);
  env->SetObjectField(caps, fPL, neu);
  jfieldID fMax = env->GetFieldID(capsCls, "mMaxSupportedInstances", "I");
  if (fMax)
  {
    jint cur = env->GetIntField(caps, fMax);
    if (cur < 2)
      env->SetIntField(caps, fMax, 2);
    LOGI("cap spoof: added P7 (0x%x/0x%x) to %s (maxInstances %d -> %d)",
         kDvheDtb, lvl, codec.c_str(), cur, cur < 2 ? 2 : cur);
  }
  else
  {
    env->ExceptionClear();
    LOGI("cap spoof: added P7 (0x%x/0x%x) to %s (mMaxSupportedInstances field not found)",
         kDvheDtb, lvl, codec.c_str());
  }
  return caps;
}

// ---- Zygisk ----
class SiloFel : public zygisk::ModuleBase
{
public:
  void onLoad(zygisk::Api* api, JNIEnv* env) override
  {
    api_ = api;
    env_ = env;
  }

  void preAppSpecialize(zygisk::AppSpecializeArgs* args) override
  {
    std::string name = jstr(env_, args->nice_name);
    target_ = false;
    for (const char* pkg : kTargetPackages)
      if (name == pkg)
        target_ = true;
    g_spoofCaps = (name == "org.siloserver.silo");
    g_diagProbe = g_spoofCaps;
    if (!target_)
    {
      api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
      return;
    }
    int dirfd = api_->getModuleDir();
    if (dirfd < 0 || !readLib(dirfd))
      LOGE("cannot read %s from the module dir", kLibName);
    if (dirfd >= 0)
      close(dirfd);
  }

  void postAppSpecialize(const zygisk::AppSpecializeArgs*) override
  {
    if (!target_)
      return;
#if defined(__arm__)
    g_libOk = loadLib();
#else
    LOGW("64-bit process: libdvfelplay is 32-bit only, FEL off");
    g_libOk = false;
#endif
    if (!g_libOk)
      return; // leave MediaCodec alone
    JNINativeMethod m[] = {
        {"native_configure",
         "([Ljava/lang/String;[Ljava/lang/Object;Landroid/view/Surface;Landroid/media/MediaCrypto;"
         "Landroid/os/IHwBinder;I)V",
         (void*)h_configure},
        {"native_queueInputBuffer", "(IIIJI)V", (void*)h_queueInputBuffer},
        {"getBuffer", "(ZI)Ljava/nio/ByteBuffer;", nullptr},
        {"native_flush", "()V", (void*)h_flush},
        {"native_stop", "()V", (void*)h_stop},
        {"native_reset", "()V", (void*)h_reset},
        {"native_release", "()V", (void*)h_release},
    };
    // getBuffer: a pass-through hook, only to get the original pointer (used to reach the input buffer)
    JNINativeMethod get[] = {{"getBuffer", "(ZI)Ljava/nio/ByteBuffer;", (void*)h_getBufferProbe}};
    api_->hookJniNativeMethods(env_, "android/media/MediaCodec", get, 1);
    o_getBuffer = (jobject(*)(JNIEnv*, jobject, jboolean, jint))get[0].fnPtr;
    if (!o_getBuffer)
    {
      LOGE("MediaCodec.getBuffer native not found: not hooking");
      g_libOk = false;
      return;
    }

    JNINativeMethod hooks[] = {m[0], m[1], m[3], m[4], m[5], m[6],
                               {"native_setup", "(Ljava/lang/String;ZZII)V", (void*)h_setup},
                               {"native_setCallback", "(Landroid/media/MediaCodec$Callback;)V",
                                (void*)h_setCallback}};
    api_->hookJniNativeMethods(env_, "android/media/MediaCodec", hooks, 8);
    o_setup = (decltype(o_setup))hooks[6].fnPtr;
    o_setCallback = (decltype(o_setCallback))hooks[7].fnPtr;
    o_configure = (decltype(o_configure))hooks[0].fnPtr;
    o_queueInputBuffer = (decltype(o_queueInputBuffer))hooks[1].fnPtr;
    o_flush = (decltype(o_flush))hooks[2].fnPtr;
    o_stop = (decltype(o_stop))hooks[3].fnPtr;
    o_reset = (decltype(o_reset))hooks[4].fnPtr;
    o_release = (decltype(o_release))hooks[5].fnPtr;
    bool all = o_configure && o_queueInputBuffer && o_flush && o_stop && o_reset && o_release &&
               o_setup && o_setCallback;
    LOGI("MediaCodec hooks %s (configure %p queue %p flush %p stop %p reset %p release %p)",
         all ? "installed" : "INCOMPLETE", hooks[0].fnPtr, hooks[1].fnPtr, hooks[2].fnPtr,
         hooks[3].fnPtr, hooks[4].fnPtr, hooks[5].fnPtr);
    if (!all)
      g_libOk = false; // configure (if hooked) then never marks a codec as candidate
    if (g_libOk && g_spoofCaps)
    {
      JNINativeMethod cap[] = {{"getCodecCapabilities",
                                "(ILjava/lang/String;)Landroid/media/MediaCodecInfo$CodecCapabilities;",
                                (void*)h_getCodecCapabilities}};
      api_->hookJniNativeMethods(env_, "android/media/MediaCodecList", cap, 1);
      o_getCodecCapabilities = (decltype(o_getCodecCapabilities))cap[0].fnPtr;
      if (!o_getCodecCapabilities)
        g_spoofCaps = false;
      LOGI("MediaCodecList.getCodecCapabilities hook %s", o_getCodecCapabilities ? "installed" : "NOT FOUND");
    }
  }

private:
  static jobject h_getBufferProbe(JNIEnv* env, jobject thiz, jboolean input, jint index)
  {
    return o_getBuffer(env, thiz, input, index);
  }
  zygisk::Api* api_ = nullptr;
  JNIEnv* env_ = nullptr;
  bool target_ = false;
};

REGISTER_ZYGISK_MODULE(SiloFel)
