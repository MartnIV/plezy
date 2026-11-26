// The immersive half of the hybrid app: an OpenXR session that shows one
// composition layer fed by an Android Surface.
//
// There are no draw calls here. A swapchain created through
// xrCreateSwapchainAndroidSurfaceKHR is written by whatever owns the Surface --
// MediaCodec under mpv, or a Canvas while bringing this up -- and the spec
// forbids the application from acquiring or releasing its images. So the frame
// loop's whole job is to wait, then submit a layer that points at it. The EGL
// context below exists only because a session needs a graphics binding; it
// never renders.
//
// Progress is reported through logcat because the VR compositor cannot be
// screen-captured on Horizon OS, which leaves no other feedback channel.

#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <sys/system_properties.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#define LOG_TAG "PlezyXR"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

// Development switches, read once per session from system properties, so a
// visual artefact can be bisected with `adb shell setprop` instead of one
// build per hypothesis. A build cycle here is minutes plus someone putting a
// headset on, which is far too slow a loop for elimination.
//
//   adb shell setprop debug.plezy.xr.no_passthrough_ext 1
//   adb shell setprop debug.plezy.xr.no_sharpen 1
//   adb shell setprop debug.plezy.xr.no_extra_swapchains 1
//   adb shell setprop debug.plezy.xr.no_video_layer 1
struct DebugSwitches {
  bool noPassthroughExtension = false;
  bool sharpen = false;
  bool noExtraSwapchains = false;
  bool noVideoLayer = false;

  static bool Flag(const char* name) {
    char value[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, value) <= 0) return false;
    return value[0] == '1';
  }

  static float Number(const char* name, float fallback) {
    char value[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, value) <= 0) return fallback;
    const float parsed = std::strtof(value, nullptr);
    return parsed > 0.0f ? parsed : fallback;
  }

  static float Optional(const char* name) {
    return Number(name, 0.0f);
  }

  // Screen geometry, tunable without a rebuild. How far away a virtual screen
  // should sit is a judgement made by wearing it, and each build-and-test
  // round costs minutes plus someone putting a headset on -- far too slow a
  // loop for choosing a number by feel.
  //
  //   adb shell setprop debug.plezy.xr.screen_distance 3.0
  //   adb shell setprop debug.plezy.xr.screen_angle 80
  //   adb shell setprop debug.plezy.xr.osd_distance 2.0
  float screenDistance = 0.0f;
  float screenAngleDegrees = 0.0f;
  float osdDistance = 0.0f;

  void Load() {
    noPassthroughExtension = Flag("debug.plezy.xr.no_passthrough_ext");
    sharpen = Flag("debug.plezy.xr.sharpen");
    noExtraSwapchains = Flag("debug.plezy.xr.no_extra_swapchains");
    noVideoLayer = Flag("debug.plezy.xr.no_video_layer");
    // Literals rather than the constants below, which are declared after this
    // struct; they are kept in step by the static_asserts beside them.
    // Zero means "unset": the screen buttons supply the value instead.
    screenDistance = Number("debug.plezy.xr.screen_distance", 0.0f);
    screenAngleDegrees = Number("debug.plezy.xr.screen_angle", 0.0f);
    osdDistance = Number("debug.plezy.xr.osd_distance", 0.0f);
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG,
                        "debug switches: passthrough_ext=%d sharpen=%d extra_swapchains=%d video_layer=%d",
                        !noPassthroughExtension, sharpen, !noExtraSwapchains, !noVideoLayer);
  }
};

DebugSwitches g_debug;

// Screen geometry. A cylinder rather than a flat quad because a wide flat panel
// at close range forces the eyes to refocus toward its edges; curving it keeps
// every point equidistant. These are the starting values -- the whole point of
// getting this on a head is to find out whether they feel right.
constexpr float kScreenRadiusMeters = 4.0f;
constexpr float kScreenCentralAngleRadians = 1.22173f;  // 70 degrees
constexpr float kScreenAspectRatio = 16.0f / 9.0f;
constexpr float kScreenHeightOffsetMeters = 0.0f;

// The control bar. Closer than the screen and below the eye line, so reading it
// is a glance down rather than a refocus across the whole picture, and it never
// covers the film.
constexpr float kOsdDistanceMeters = 2.6f;
// The defaults in DebugSwitches::Load are written as literals because that
// struct is declared first; these keep the two from drifting apart.
static_assert(kScreenRadiusMeters == 4.0f, "update the screen_distance default");
static_assert(kOsdDistanceMeters == 2.6f, "update the osd_distance default");
constexpr float kOsdHeightOffsetMeters = -0.75f;
constexpr float kOsdWidthMeters = 1.62f;
// Higher than the bar strictly needs on screen, because it is magnified
// across a metre and a half of virtual width and every soft edge shows.
constexpr int kOsdPixelWidth = 1792;
// Taller than before: the bar now has three rows -- title, progress, and the
// transport and buttons -- which is the arrangement every video player uses
// and the one a viewer already knows how to read.
constexpr int kOsdPixelHeight = 460;

// How a 3D film packs both eyes into one picture. The container rarely says,
// so the panel guesses from the file name (Avatar 3D H-SBS) and the viewer can
// cycle it with the grip, which Kotlin remembers for that film.
enum class StereoMode { Mono = 0, SideBySide = 1, TopBottom = 2 };

// The layouts the grip cycles through. Swapped variants exist because a few
// releases put the right eye first and no name says so: the depth then reads
// inside-out, which is uncomfortable rather than obviously wrong.
constexpr int kStereoLayoutCount = 5;
StereoMode StereoOf(int layout) {
  switch (layout) {
    case 1: case 3: return StereoMode::SideBySide;
    case 2: case 4: return StereoMode::TopBottom;
    default: return StereoMode::Mono;
  }
}
bool EyesSwapped(int layout) { return layout == 3 || layout == 4; }

// In 3D, subtitles float this much closer than the screen. On the screen
// itself they sit at the film's zero depth, so anything that comes out of it
// passes in front of the words while the eye is still focused on them, which
// is the commonest complaint about 3D subtitles. Same angular size, so they
// read no larger, just nearer.
constexpr float kStereoSubtitleDepthFactor = 0.85f;

// What sits behind the screen.
enum class Background { Black = 0, Space = 1, Passthrough = 2 };

// The starfield's equirect texture. Wide and short because it wraps the whole
// horizon but most of it is empty sky; stars are points, so resolution buys
// little beyond this.
// 4096x2048 over a full sphere puts roughly a thousand pixels across the
// field of view. 2048 wide looked soft because a Quest 3 eye sees about a
// quarter of the horizon at once, so half the texture's width was being
// magnified across the whole display.
// Matches the bundled panorama exactly, so it maps onto the sphere without
// being resampled on the way in.
constexpr int kStarfieldWidth = 6000;
constexpr int kStarfieldHeight = 3000;

// Where the bar's controls are, in OSD pixels, as Kotlin last drew them. The
// layout lives with the drawing code; hit-testing lives here so hovering
// needs no round trip per frame.
struct HitRegion {
  int id;
  float left, top, right, bottom;
};
// The timeline's region id: a drag target rather than a button.
constexpr int kRegionTimeline = 100;

// The laser and its cursor. Small textures painted once from native code.
constexpr int kBeamPixelWidth = 16;
constexpr int kBeamPixelHeight = 256;
constexpr int kCursorPixelSize = 64;
// Beam width and the cursor's diameter at the bar, before screen scaling.
constexpr float kBeamWidthMeters = 0.006f;
constexpr float kCursorSizeMeters = 0.032f;
// How far the beam reaches when it is not touching the bar.
constexpr float kBeamFreeLengthMeters = 1.6f;

// The control bar's buttons, navigated with the stick rather than pointed at.
// Focus 0 is the play/pause disc the bar already draws at its left edge, not
// a button of its own: the state is shown there, so a separate control saying
// the same thing would be two answers to one question. 1 and 2 are the pills
// on the right.
// Everything goes through the bar. The stick moves between controls and A
// presses the one that is lit -- nothing acts directly any more, so there is
// no hidden second way to do things and no unfocused state in which the bar
// shows no highlight at all.
constexpr int kButtonCount = 7;
constexpr int kButtonSeekBack = 0;
constexpr int kButtonPlayPause = 1;
constexpr int kButtonSeekForward = 2;
constexpr int kButtonScreen = 3;
constexpr int kButtonTilt = 4;
constexpr int kButtonBackground = 5;
// Last, and drawn with a gap before it. Leaving is the one control here that
// ends what the viewer is doing, and it should not sit shoulder to shoulder
// with the ones that merely adjust it.
constexpr int kButtonBackToPanel = 6;
// Play/pause is where focus starts: the middle of the transport group, one
// step from the seek controls either side.
constexpr int kInitialFocus = kButtonPlayPause;

// Screen presets. Distance and angle are deliberately varied together: angle
// decides how much of the view the picture fills, distance decides how far the
// eyes focus, and the comfortable pairings are not independent. A big screen
// pushed close is tiring; a small one far away is pointless.
struct ScreenPreset {
  float distanceMeters;
  float angleDegrees;
};
constexpr ScreenPreset kScreenPresets[] = {
    {2.4f, 84.0f},  // close
    {3.2f, 74.0f},  // standard
    {4.6f, 64.0f},  // cinema
};
constexpr int kScreenPresetCount = 3;
constexpr int kDefaultScreenPreset = 1;

struct Session {
  JavaVM* vm = nullptr;
  jobject activity = nullptr;  // global ref

  XrInstance instance = XR_NULL_HANDLE;
  XrSystemId systemId = XR_NULL_SYSTEM_ID;
  XrSession session = XR_NULL_HANDLE;
  // The space the screen lives in. Re-created on every recentre so it sits
  // where the viewer is looking, rather than wherever the headset happened to
  // be when the session started -- which is a desk as often as a face.
  XrSpace space = XR_NULL_HANDLE;
  // Reads the head pose. VIEW is head-locked by definition, so locating it
  // against LOCAL gives where the viewer is and which way they face.
  XrSpace viewSpace = XR_NULL_HANDLE;
  XrSpace localSpace = XR_NULL_HANDLE;
  std::atomic<bool> recenterRequested{true};  // the first frame places the screen
  XrSwapchain swapchain = XR_NULL_HANDLE;
  XrSwapchain osdSwapchain = XR_NULL_HANDLE;
  jobject osdSurface = nullptr;  // global ref
  // mpv's own OSD plane, the same size as the picture and composited over it
  // with the same geometry, so subtitles land where the player put them.
  XrSwapchain subtitleSwapchain = XR_NULL_HANDLE;
  jobject subtitleSurface = nullptr;  // global ref
  std::atomic<bool> osdVisible{false};
  XrSessionState state = XR_SESSION_STATE_UNKNOWN;

  // Controller input. The Touch controllers are not Android input devices --
  // dumpsys lists only the audio card and the power keys -- so they exist for
  // this app solely through OpenXR's action system.
  XrActionSet actionSet = XR_NULL_HANDLE;
  XrAction playPauseAction = XR_NULL_HANDLE;
  XrAction exitAction = XR_NULL_HANDLE;
  XrAction seekAction = XR_NULL_HANDLE;
  XrAction recenterAction = XR_NULL_HANDLE;
  XrAction stereoAction = XR_NULL_HANDLE;
  // Pointing, as in the panel: an aim pose per hand and the trigger to press.
  XrAction aimAction = XR_NULL_HANDLE;
  XrAction triggerAction = XR_NULL_HANDLE;
  XrPath handPaths[2] = {XR_NULL_PATH, XR_NULL_PATH};  // left, right
  XrSpace aimSpaces[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
  // The hand that last pulled its trigger owns the laser. Right by default.
  int activeHand = 1;
  XrTime lastDisplayTime = 0;
  // The bar's placement last frame, in `space`. PollInput runs before the
  // frame is built, so it hit-tests against where the bar was a frame ago.
  XrVector3f osdCentre{0.0f, 0.0f, 0.0f};
  float osdWidth = 0.0f;
  float osdHeight = 0.0f;
  // What the laser is doing, for SubmitFrame to draw.
  bool pointerTracked = false;
  XrVector3f pointerOrigin{0.0f, 0.0f, 0.0f};
  XrVector3f pointerDirection{0.0f, 0.0f, -1.0f};
  float pointerLength = 0.0f;
  bool pointerOnOsd = false;
  int hoverRegion = -1;
  bool dragging = false;
  int lastScrub = -1;
  int lastScrubSent = -1;
  std::chrono::steady_clock::time_point lastScrubTime{};
  bool triggerHeldOnFocus = false;
  std::chrono::steady_clock::time_point lastKeepAlive{};
  std::mutex hitMutex;
  std::vector<HitRegion> hitRegions;
  XrSwapchain beamSwapchain = XR_NULL_HANDLE;
  XrSwapchain cursorSwapchain = XR_NULL_HANDLE;
  std::atomic<int> stereoMode{static_cast<int>(StereoMode::Mono)};
  // The film's frame rate, pushed from Dart. Applied once the session exists;
  // playback usually starts before the viewer moves it to the big screen.
  std::atomic<float> contentFps{0.0f};
  // The film's display aspect (width/height after its pixel aspect), and
  // whether the renderer letterboxed it into the swapchain itself. 0 = not
  // known yet; the screen then stays 16:9.
  //
  // The two renderers fill the swapchain differently. mpv's mediacodec vo
  // queues decoded frames straight into the Surface, so the buffer IS the
  // picture at whatever shape it has, and the compositor stretches it over
  // the layer. A GL vo (shaders, tone mapping) renders into the full
  // swapchain with the picture fitted inside it, bars and all.
  std::atomic<float> contentAspect{0.0f};
  std::atomic<bool> contentLetterboxed{false};
  std::atomic<bool> refreshRatePending{false};

  std::atomic<int> background{static_cast<int>(Background::Black)};
  std::atomic<int> screenPreset{kDefaultScreenPreset};
  // Whether a recentre may tilt the screen to match where the viewer is
  // actually looking. Off by default: seated, an upright screen is right and a
  // tilted one is a mistake. On, it puts the picture overhead for someone
  // lying down, which no amount of yaw can do.
  std::atomic<bool> tiltFree{false};
  XrSwapchain starfieldSwapchain = XR_NULL_HANDLE;
  jobject starfieldSurface = nullptr;  // global ref
  XrPassthroughFB passthrough = XR_NULL_HANDLE;
  XrPassthroughLayerFB passthroughLayer = XR_NULL_HANDLE;
  bool passthroughStarted = false;

  // -1 when the viewer is watching rather than navigating. The stick doubles
  // as seek and as a d-pad, and this is which of the two it currently means.
  std::atomic<int> uiFocus{kInitialFocus};
  int lastSeekVertical = 0;
  // Hold-to-repeat state. A stick held over is a request to keep going, and
  // one nudge per push makes crossing a two-hour film absurd.
  std::chrono::steady_clock::time_point holdStart{};
  std::chrono::steady_clock::time_point lastRepeat{};
  bool actionsAttached = false;
  // Rising-edge latch for the stick, so holding it does not spray seeks.
  int lastSeekDirection = 0;
  bool running = false;  // between xrBeginSession and xrEndSession

  EGLDisplay eglDisplay = EGL_NO_DISPLAY;
  EGLContext eglContext = EGL_NO_CONTEXT;
  EGLSurface eglSurface = EGL_NO_SURFACE;
  EGLConfig eglConfig = nullptr;

  int32_t width = 0;
  int32_t height = 0;

  std::thread thread;
  std::atomic<bool> quit{false};

  // The Surface handed back to Kotlin, published once the swapchain exists.
  // Cached from nativeStart, which runs on a Java thread. FindClass on the
  // session thread would use the system class loader -- that thread was
  // created by native code and has no app class loader -- so it cannot see
  // this app's classes and fails silently. Every controller press was being
  // resolved into nothing that way.
  jclass sessionClass = nullptr;  // global ref
  jmethodID onSessionEndedMethod = nullptr;
  jmethodID onInputMethod = nullptr;

  std::mutex surfaceMutex;
  std::condition_variable surfaceReady;
  jobject surface = nullptr;  // global ref
  bool surfaceResolved = false;  // set even on failure, so callers stop waiting
};

Session g_session;

bool InitializeLoader(JavaVM* vm, jobject activity) {
  PFN_xrInitializeLoaderKHR initializeLoader = nullptr;
  if (XR_FAILED(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                      reinterpret_cast<PFN_xrVoidFunction*>(&initializeLoader)))) {
    LOGE("xrInitializeLoaderKHR unavailable");
    return false;
  }
  XrLoaderInitInfoAndroidKHR init{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
  init.applicationVM = vm;
  init.applicationContext = activity;
  return XR_SUCCEEDED(initializeLoader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&init)));
}

bool CreateEgl(Session& s) {
  s.eglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (s.eglDisplay == EGL_NO_DISPLAY || !eglInitialize(s.eglDisplay, nullptr, nullptr)) {
    LOGE("eglInitialize failed");
    return false;
  }
  const EGLint configAttribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                  EGL_RED_SIZE,  8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                  EGL_NONE};
  EGLint configCount = 0;
  if (!eglChooseConfig(s.eglDisplay, configAttribs, &s.eglConfig, 1, &configCount) || configCount == 0) {
    LOGE("eglChooseConfig found no ES3 config");
    return false;
  }
  const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  s.eglContext = eglCreateContext(s.eglDisplay, s.eglConfig, EGL_NO_CONTEXT, contextAttribs);
  if (s.eglContext == EGL_NO_CONTEXT) {
    LOGE("eglCreateContext failed");
    return false;
  }
  // A 1x1 pbuffer purely so the context can be made current; nothing is drawn
  // into it. The runtime composites the surface swapchain directly.
  const EGLint surfaceAttribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  s.eglSurface = eglCreatePbufferSurface(s.eglDisplay, s.eglConfig, surfaceAttribs);
  if (s.eglSurface == EGL_NO_SURFACE || !eglMakeCurrent(s.eglDisplay, s.eglSurface, s.eglSurface, s.eglContext)) {
    LOGE("could not make the EGL context current");
    return false;
  }
  return true;
}

void DestroyEgl(Session& s) {
  if (s.eglDisplay == EGL_NO_DISPLAY) return;
  eglMakeCurrent(s.eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (s.eglSurface != EGL_NO_SURFACE) eglDestroySurface(s.eglDisplay, s.eglSurface);
  if (s.eglContext != EGL_NO_CONTEXT) eglDestroyContext(s.eglDisplay, s.eglContext);
  eglTerminate(s.eglDisplay);
  s.eglDisplay = EGL_NO_DISPLAY;
  s.eglContext = EGL_NO_CONTEXT;
  s.eglSurface = EGL_NO_SURFACE;
}

bool CreateInstanceAndSystem(Session& s) {
  std::vector<const char*> extensions{
      XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
      XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
      "XR_KHR_android_surface_swapchain",
      "XR_KHR_composition_layer_cylinder",
      // Corrects the origin mismatch between Surface producers and the
      // compositor; see the layout chained onto the layer in SubmitFrame.
      "XR_FB_composition_layer_image_layout",
      // Compositor-side sharpening for the picture layer.
      "XR_FB_composition_layer_settings",
      // Lets the headset run at a multiple of the film's frame rate.
      "XR_FB_display_refresh_rate",
      // Additive compositing for the subtitle plane; see SubmitFrame.
      "XR_FB_composition_layer_alpha_blend",
  };
  // The room behind the screen. Separated so it can be left out while
  // bisecting a visual artefact.
  if (!g_debug.noPassthroughExtension) extensions.push_back("XR_FB_passthrough");

  XrInstanceCreateInfoAndroidKHR androidInfo{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  androidInfo.applicationVM = s.vm;
  androidInfo.applicationActivity = s.activity;

  XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
  createInfo.next = &androidInfo;
  createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
  createInfo.enabledExtensionNames = extensions.data();
  std::strncpy(createInfo.applicationInfo.applicationName, "Plezy", XR_MAX_APPLICATION_NAME_SIZE - 1);
  createInfo.applicationInfo.applicationVersion = 1;
  std::strncpy(createInfo.applicationInfo.engineName, "plezy_xr", XR_MAX_ENGINE_NAME_SIZE - 1);
  createInfo.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;

  XrResult result = xrCreateInstance(&createInfo, &s.instance);
  if (XR_FAILED(result)) {
    LOGE("xrCreateInstance failed: %d", result);
    return false;
  }

  XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
  systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  result = xrGetSystem(s.instance, &systemInfo, &s.systemId);
  if (XR_FAILED(result)) {
    LOGE("xrGetSystem failed: %d", result);
    return false;
  }
  return true;
}

bool CreateSession(Session& s) {
  // Required before session creation even though the returned versions are not
  // otherwise used; runtimes reject the session if it is skipped.
  PFN_xrGetOpenGLESGraphicsRequirementsKHR getRequirements = nullptr;
  if (XR_SUCCEEDED(xrGetInstanceProcAddr(s.instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                                         reinterpret_cast<PFN_xrVoidFunction*>(&getRequirements))) &&
      getRequirements != nullptr) {
    XrGraphicsRequirementsOpenGLESKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    getRequirements(s.instance, s.systemId, &requirements);
  } else {
    LOGW("xrGetOpenGLESGraphicsRequirementsKHR unavailable");
  }

  XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
  binding.display = s.eglDisplay;
  binding.config = s.eglConfig;
  binding.context = s.eglContext;

  XrSessionCreateInfo createInfo{XR_TYPE_SESSION_CREATE_INFO};
  createInfo.next = &binding;
  createInfo.systemId = s.systemId;
  XrResult result = xrCreateSession(s.instance, &createInfo, &s.session);
  if (XR_FAILED(result)) {
    LOGE("xrCreateSession failed: %d", result);
    return false;
  }

  // LOCAL keeps the screen fixed relative to where the viewer was when playback
  // started, which is what a cinema screen should do; STAGE would tie it to the
  // room's floor and guardian instead.
  XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
  result = xrCreateReferenceSpace(s.session, &spaceInfo, &s.localSpace);
  if (XR_FAILED(result)) {
    LOGE("xrCreateReferenceSpace(LOCAL) failed: %d", result);
    return false;
  }
  // Until the first recentre lands, the screen hangs off the raw LOCAL origin.
  result = xrCreateReferenceSpace(s.session, &spaceInfo, &s.space);
  if (XR_FAILED(result)) {
    LOGE("xrCreateReferenceSpace(content) failed: %d", result);
    return false;
  }

  XrReferenceSpaceCreateInfo viewInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  viewInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  viewInfo.poseInReferenceSpace.orientation.w = 1.0f;
  result = xrCreateReferenceSpace(s.session, &viewInfo, &s.viewSpace);
  if (XR_FAILED(result)) {
    // Not fatal: without it the screen simply cannot be recentred.
    LOGE("xrCreateReferenceSpace(VIEW) failed: %d", result);
    s.viewSpace = XR_NULL_HANDLE;
  }
  return true;
}

// Moves the screen in front of the viewer, facing them.
//
// Only the yaw of the head pose is kept. Carrying pitch and roll across would
// tilt the screen to whatever angle the viewer's head happened to be at, which
// is unpleasant to watch and worse to correct; a cinema screen should always
// stand upright.
// Returns false when the head pose is not yet known, so the caller can keep
// asking. Tracking is routinely unavailable for the first frames -- the headset
// is being picked up, or is still on a desk -- and giving up after one attempt
// leaves the screen pinned to the raw origin for the whole film.
bool RecenterScreen(Session& s, XrTime time) {
  if (s.viewSpace == XR_NULL_HANDLE || s.localSpace == XR_NULL_HANDLE) return false;

  XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
  if (XR_FAILED(xrLocateSpace(s.viewSpace, s.localSpace, time, &location))) return false;
  const bool usable = (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                      (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
  if (!usable) return false;

  const XrQuaternionf& q = location.pose.orientation;

  // Where the head is pointing, as a direction rather than a rotation: taking
  // yaw and pitch from the forward vector drops roll, so the screen never
  // arrives tilted sideways because the viewer's head happened to be.
  const float fx = 2.0f * (q.x * q.z + q.w * q.y);
  const float fy = 2.0f * (q.y * q.z - q.w * q.x);
  const float fz = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
  // OpenXR looks down -Z, so forward is the negated third column.
  const float dirX = -fx;
  const float dirY = -fy;
  const float dirZ = -fz;

  const float yaw = std::atan2(dirX, dirZ) + 3.14159265f;
  const float pitch = s.tiltFree.load() ? std::asin(std::clamp(dirY, -1.0f, 1.0f)) : 0.0f;

  // q = yaw about Y, then pitch about the rotated X.
  const float cy = std::cos(yaw * 0.5f);
  const float sy = std::sin(yaw * 0.5f);
  const float cp = std::cos(pitch * 0.5f);
  const float sp = std::sin(pitch * 0.5f);

  XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  info.poseInReferenceSpace.position = location.pose.position;
  info.poseInReferenceSpace.orientation.x = cy * sp;
  info.poseInReferenceSpace.orientation.y = sy * cp;
  info.poseInReferenceSpace.orientation.z = -sy * sp;
  info.poseInReferenceSpace.orientation.w = cy * cp;

  XrSpace recentred = XR_NULL_HANDLE;
  if (XR_FAILED(xrCreateReferenceSpace(s.session, &info, &recentred))) return false;

  XrSpace previous = s.space;
  s.space = recentred;
  if (previous != XR_NULL_HANDLE) xrDestroySpace(previous);
  LOGI("screen recentred");
  return true;
}

// Action codes shared with ImmersiveSession.onInputFromNative.
constexpr int kInputPlayPause = 1;
constexpr int kInputSeekBackward = 2;
constexpr int kInputSeekForward = 3;
constexpr int kInputExit = 4;
// The laser is resting on the bar: keep it up.
constexpr int kInputKeepAlive = 5;
// A trigger pull while the bar is hidden: bring it up, press nothing.
constexpr int kInputShowBar = 6;
// Timeline drag, as base + position in ten-thousandths of the film. Scrub
// previews while held; seek-to commits on release.
constexpr int kInputScrubBase = 100000;
constexpr int kInputSeekToBase = 200000;
constexpr int kInputFractionScale = 10000;
// 3D layout, reported as a base plus the mode so it needs no second callback
// (and therefore no second R8 keep rule).
constexpr int kInputStereoModeBase = 10;
// Which button is focused (base + index), or base - 1 for none.
constexpr int kInputFocusBase = 20;
// Which background is showing (base + mode).
constexpr int kInputBackgroundBase = 30;
// Which screen preset is active (base + index).
constexpr int kInputScreenBase = 40;
// Whether the screen may tilt (base + 0 upright, base + 1 free).
constexpr int kInputTiltBase = 50;


XrPath ToPath(XrInstance instance, const char* text) {
  XrPath path = XR_NULL_PATH;
  xrStringToPath(instance, text, &path);
  return path;
}

bool CreateInput(Session& s) {
  XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
  std::strncpy(setInfo.actionSetName, "player", XR_MAX_ACTION_SET_NAME_SIZE - 1);
  std::strncpy(setInfo.localizedActionSetName, "Player", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE - 1);
  if (XR_FAILED(xrCreateActionSet(s.instance, &setInfo, &s.actionSet))) {
    LOGE("xrCreateActionSet failed");
    return false;
  }

  s.handPaths[0] = ToPath(s.instance, "/user/hand/left");
  s.handPaths[1] = ToPath(s.instance, "/user/hand/right");
  const auto createAction = [&](const char* name, const char* localized, XrActionType type, XrAction* out,
                                bool perHand = false) {
    XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
    std::strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
    std::strncpy(info.localizedActionName, localized, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
    info.actionType = type;
    // Per hand where the hand matters: each controller has its own laser.
    if (perHand) {
      info.countSubactionPaths = 2;
      info.subactionPaths = s.handPaths;
    }
    return XR_SUCCEEDED(xrCreateAction(s.actionSet, &info, out));
  };

  if (!createAction("play_pause", "Play or pause", XR_ACTION_TYPE_BOOLEAN_INPUT, &s.playPauseAction) ||
      !createAction("exit_immersive", "Leave the big screen", XR_ACTION_TYPE_BOOLEAN_INPUT, &s.exitAction) ||
      !createAction("recenter", "Bring the screen in front of me", XR_ACTION_TYPE_BOOLEAN_INPUT, &s.recenterAction) ||
      !createAction("stereo_mode", "Change the 3D layout", XR_ACTION_TYPE_BOOLEAN_INPUT, &s.stereoAction) ||
      !createAction("seek", "Seek", XR_ACTION_TYPE_VECTOR2F_INPUT, &s.seekAction) ||
      !createAction("aim", "Point", XR_ACTION_TYPE_POSE_INPUT, &s.aimAction, true) ||
      !createAction("select", "Press what you point at", XR_ACTION_TYPE_BOOLEAN_INPUT, &s.triggerAction, true)) {
    LOGE("could not create the player actions");
    return false;
  }

  // Both hands are bound for every action: a viewer lying on a sofa should not
  // have to work out which controller the app decided to listen to.
  const std::vector<XrActionSuggestedBinding> bindings{
      {s.playPauseAction, ToPath(s.instance, "/user/hand/right/input/a/click")},
      {s.playPauseAction, ToPath(s.instance, "/user/hand/left/input/x/click")},
      {s.exitAction, ToPath(s.instance, "/user/hand/right/input/b/click")},
      {s.exitAction, ToPath(s.instance, "/user/hand/left/input/y/click")},
      {s.seekAction, ToPath(s.instance, "/user/hand/right/input/thumbstick")},
      {s.seekAction, ToPath(s.instance, "/user/hand/left/input/thumbstick")},
      // Clicking the stick, which is otherwise unused here and hard to hit by
      // accident while nudging it to skip.
      {s.recenterAction, ToPath(s.instance, "/user/hand/right/input/thumbstick/click")},
      {s.recenterAction, ToPath(s.instance, "/user/hand/left/input/thumbstick/click")},
      // Grip, which nothing else here uses.
      {s.stereoAction, ToPath(s.instance, "/user/hand/right/input/squeeze/value")},
      {s.stereoAction, ToPath(s.instance, "/user/hand/left/input/squeeze/value")},
      {s.aimAction, ToPath(s.instance, "/user/hand/right/input/aim/pose")},
      {s.aimAction, ToPath(s.instance, "/user/hand/left/input/aim/pose")},
      {s.triggerAction, ToPath(s.instance, "/user/hand/right/input/trigger/value")},
      {s.triggerAction, ToPath(s.instance, "/user/hand/left/input/trigger/value")},
  };

  XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
  suggested.interactionProfile = ToPath(s.instance, "/interaction_profiles/oculus/touch_controller");
  suggested.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
  suggested.suggestedBindings = bindings.data();
  const XrResult suggestResult = xrSuggestInteractionProfileBindings(s.instance, &suggested);
  if (XR_FAILED(suggestResult)) {
    LOGE("xrSuggestInteractionProfileBindings failed: %d", suggestResult);
    return false;
  }

  XrSessionActionSetsAttachInfo attachInfo{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  attachInfo.countActionSets = 1;
  attachInfo.actionSets = &s.actionSet;
  const XrResult attachResult = xrAttachSessionActionSets(s.session, &attachInfo);
  if (XR_FAILED(attachResult)) {
    LOGE("xrAttachSessionActionSets failed: %d", attachResult);
    return false;
  }
  s.actionsAttached = true;
  for (int hand = 0; hand < 2; ++hand) {
    XrActionSpaceCreateInfo spaceInfo{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    spaceInfo.action = s.aimAction;
    spaceInfo.subactionPath = s.handPaths[hand];
    spaceInfo.poseInActionSpace.orientation.w = 1.0f;
    if (XR_FAILED(xrCreateActionSpace(s.session, &spaceInfo, &s.aimSpaces[hand]))) {
      // Not fatal: the stick and buttons still work without a laser.
      LOGE("could not create the aim space for hand %d", hand);
      s.aimSpaces[hand] = XR_NULL_HANDLE;
    }
  }
  LOGI("controller actions attached");
  return true;
}

// Runs the headset at a whole multiple of the film's frame rate.
//
// 24fps on a 72Hz display shows every frame for exactly three refreshes; on
// 90Hz it alternates three and four, and that unevenness is the judder that
// makes panning shots look wrong. It is far more obvious in a headset than on
// a television, because the screen is fixed in the world and the eye tracks
// across it.
void ApplyRefreshRateForContent(Session& s) {
  const float fps = s.contentFps.load();
  if (fps <= 0.0f) return;

  PFN_xrEnumerateDisplayRefreshRatesFB enumerateRates = nullptr;
  PFN_xrRequestDisplayRefreshRateFB requestRate = nullptr;
  if (XR_FAILED(xrGetInstanceProcAddr(s.instance, "xrEnumerateDisplayRefreshRatesFB",
                                      reinterpret_cast<PFN_xrVoidFunction*>(&enumerateRates))) ||
      XR_FAILED(xrGetInstanceProcAddr(s.instance, "xrRequestDisplayRefreshRateFB",
                                      reinterpret_cast<PFN_xrVoidFunction*>(&requestRate))) ||
      enumerateRates == nullptr || requestRate == nullptr) {
    return;
  }

  uint32_t count = 0;
  if (XR_FAILED(enumerateRates(s.session, 0, &count, nullptr)) || count == 0) return;
  std::vector<float> rates(count, 0.0f);
  if (XR_FAILED(enumerateRates(s.session, count, &count, rates.data()))) return;

  // Pick the rate closest to a whole multiple of the content, and among
  // equally good candidates the highest -- a higher refresh is smoother for
  // everything that is not the film, the control bar and head motion included.
  float best = 0.0f;
  float bestError = 1e9f;
  for (const float rate : rates) {
    if (rate <= 0.0f) continue;
    const float multiple = rate / fps;
    const float error = std::fabs(multiple - std::round(multiple));
    if (error < bestError - 1e-4f || (std::fabs(error - bestError) <= 1e-4f && rate > best)) {
      best = rate;
      bestError = error;
    }
  }
  if (best <= 0.0f) return;

  const XrResult result = requestRate(s.session, best);
  if (XR_SUCCEEDED(result)) {
    LOGI("display refresh %.2f Hz for %.3f fps content (error %.4f)", best, fps, bestError);
  } else {
    LOGE("xrRequestDisplayRefreshRateFB(%.2f) failed: %d", best, result);
  }
}

// Fills a surface swapchain once from the CPU. For the laser and its cursor:
// textures this small are not worth a GL path, and drawing them here keeps
// the pointer independent of anything Kotlin is doing.
template <typename Pixel>
bool PaintSurface(JNIEnv* env, jobject surface, int width, int height, const Pixel& pixel) {
  ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
  if (window == nullptr) return false;
  ANativeWindow_setBuffersGeometry(window, width, height, WINDOW_FORMAT_RGBA_8888);
  ANativeWindow_Buffer buffer;
  if (ANativeWindow_lock(window, &buffer, nullptr) != 0) {
    ANativeWindow_release(window);
    return false;
  }
  for (int y = 0; y < buffer.height; ++y) {
    auto* row = static_cast<uint8_t*>(buffer.bits) + static_cast<size_t>(y) * buffer.stride * 4;
    for (int x = 0; x < buffer.width; ++x) {
      float r, g, b, a;
      pixel(x, y, r, g, b, a);
      row[x * 4 + 0] = static_cast<uint8_t>(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
      row[x * 4 + 1] = static_cast<uint8_t>(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
      row[x * 4 + 2] = static_cast<uint8_t>(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
      row[x * 4 + 3] = static_cast<uint8_t>(std::clamp(a, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
  }
  ANativeWindow_unlockAndPost(window);
  ANativeWindow_release(window);
  return true;
}

// The laser and the dot where it lands, in the bar's accent blue.
void CreatePointerSwapchains(Session& s, JNIEnv* env, PFN_xrCreateSwapchainAndroidSurfaceKHR create) {
  const auto make = [&](int w, int h, XrSwapchain* out, jobject* surface) {
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    info.width = static_cast<uint32_t>(w);
    info.height = static_cast<uint32_t>(h);
    if (XR_FAILED(create(s.session, &info, out, surface)) || *surface == nullptr) {
      *out = XR_NULL_HANDLE;
      return false;
    }
    return true;
  };

  jobject beamSurface = nullptr;
  if (make(kBeamPixelWidth, kBeamPixelHeight, &s.beamSwapchain, &beamSurface)) {
    // Soft across its width; brightest at the hand, fading toward the bar so
    // the cursor, not the line, reads as where it lands. Row 0 is the far end.
    PaintSurface(env, beamSurface, kBeamPixelWidth, kBeamPixelHeight,
                 [](int x, int y, float& r, float& g, float& b, float& a) {
                   const float across = std::fabs((x + 0.5f) / kBeamPixelWidth * 2.0f - 1.0f);
                   const float along = (y + 0.5f) / kBeamPixelHeight;  // 0 far, 1 at the hand
                   const float core = std::max(0.0f, 1.0f - across * across);
                   const float nearFade = std::min(1.0f, (1.0f - along) * 12.0f);
                   r = 0.70f + 0.30f * core;
                   g = 0.82f + 0.18f * core;
                   b = 1.0f;
                   a = core * (0.25f + 0.55f * along) * nearFade;
                 });
    env->DeleteLocalRef(beamSurface);
  } else {
    LOGE("could not create the laser swapchain; pointing works without the beam");
  }

  jobject cursorSurface = nullptr;
  if (make(kCursorPixelSize, kCursorPixelSize, &s.cursorSwapchain, &cursorSurface)) {
    // A white dot with a blue halo, legible on the dark bar and on a pale
    // focused button alike.
    PaintSurface(env, cursorSurface, kCursorPixelSize, kCursorPixelSize,
                 [](int x, int y, float& r, float& g, float& b, float& a) {
                   const float cx = (x + 0.5f) / kCursorPixelSize * 2.0f - 1.0f;
                   const float cy = (y + 0.5f) / kCursorPixelSize * 2.0f - 1.0f;
                   const float d = std::sqrt(cx * cx + cy * cy);
                   const float dot = std::clamp((0.42f - d) / 0.06f, 0.0f, 1.0f);
                   const float halo = std::clamp((1.0f - d) / 0.58f, 0.0f, 1.0f);
                   r = 0.55f + 0.45f * dot;
                   g = 0.75f + 0.25f * dot;
                   b = 1.0f;
                   a = std::max(dot, halo * halo * 0.55f);
                 });
    env->DeleteLocalRef(cursorSurface);
  } else {
    LOGE("could not create the cursor swapchain");
  }
}

bool CreateSurfaceSwapchain(Session& s, JNIEnv* env) {
  PFN_xrCreateSwapchainAndroidSurfaceKHR createSurfaceSwapchain = nullptr;
  if (XR_FAILED(xrGetInstanceProcAddr(s.instance, "xrCreateSwapchainAndroidSurfaceKHR",
                                      reinterpret_cast<PFN_xrVoidFunction*>(&createSurfaceSwapchain))) ||
      createSurfaceSwapchain == nullptr) {
    LOGE("xrCreateSwapchainAndroidSurfaceKHR unavailable");
    return false;
  }

  // format, sampleCount, faceCount, arraySize and mipCount must be *zero* here,
  // not the 1 an ordinary swapchain takes: the Android Surface owns those
  // properties, so the application is forbidden from stating them. Passing 1
  // returns XR_ERROR_VALIDATION_FAILURE.
  XrSwapchainCreateInfo createInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  createInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  createInfo.width = static_cast<uint32_t>(s.width);
  createInfo.height = static_cast<uint32_t>(s.height);
  createInfo.format = 0;
  createInfo.faceCount = 0;
  createInfo.arraySize = 0;
  createInfo.mipCount = 0;
  createInfo.sampleCount = 0;

  jobject localSurface = nullptr;
  const XrResult result = createSurfaceSwapchain(s.session, &createInfo, &s.swapchain, &localSurface);
  if (XR_FAILED(result) || localSurface == nullptr) {
    LOGE("xrCreateSwapchainAndroidSurfaceKHR failed: %d", result);
    return false;
  }
  s.surface = env->NewGlobalRef(localSurface);
  LOGI("surface swapchain ready %dx%d", s.width, s.height);

  // The control bar gets its own swapchain rather than being drawn into the
  // picture: the video surface is written by MediaCodec frame by frame, so
  // anything composited into it would be overwritten immediately, and keeping
  // them apart also means the bar can appear and disappear without touching
  // the film.
  if (g_debug.noExtraSwapchains) return true;

  XrSwapchainCreateInfo osdInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  osdInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  osdInfo.width = kOsdPixelWidth;
  osdInfo.height = kOsdPixelHeight;
  osdInfo.format = 0;
  osdInfo.faceCount = 0;
  osdInfo.arraySize = 0;
  osdInfo.mipCount = 0;
  osdInfo.sampleCount = 0;

  jobject localOsdSurface = nullptr;
  const XrResult osdResult = createSurfaceSwapchain(s.session, &osdInfo, &s.osdSwapchain, &localOsdSurface);
  if (XR_FAILED(osdResult) || localOsdSurface == nullptr) {
    // Not fatal: the film is still watchable without a control bar.
    LOGE("could not create the OSD swapchain: %d", osdResult);
    s.osdSwapchain = XR_NULL_HANDLE;
    return true;
  }
  s.osdSurface = env->NewGlobalRef(localOsdSurface);
  LOGI("osd swapchain ready %dx%d", kOsdPixelWidth, kOsdPixelHeight);
  CreatePointerSwapchains(s, env, createSurfaceSwapchain);

  XrSwapchainCreateInfo starInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  starInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  starInfo.width = kStarfieldWidth;
  starInfo.height = kStarfieldHeight;
  starInfo.format = 0;
  starInfo.faceCount = 0;
  starInfo.arraySize = 0;
  starInfo.mipCount = 0;
  starInfo.sampleCount = 0;

  jobject localStarSurface = nullptr;
  const XrResult starResult = createSurfaceSwapchain(s.session, &starInfo, &s.starfieldSwapchain, &localStarSurface);
  if (XR_FAILED(starResult) || localStarSurface == nullptr) {
    LOGE("could not create the starfield swapchain: %d", starResult);
    s.starfieldSwapchain = XR_NULL_HANDLE;
    return true;
  }
  s.starfieldSurface = env->NewGlobalRef(localStarSurface);
  LOGI("starfield swapchain ready %dx%d", kStarfieldWidth, kStarfieldHeight);

  // Subtitles: mpv renders them into their own plane rather than burning them
  // into the picture, which is why the panel has a separate OSD SurfaceView.
  // Without an equivalent here they simply vanish on the big screen.
  XrSwapchainCreateInfo subtitleInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  subtitleInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  subtitleInfo.width = static_cast<uint32_t>(s.width);
  subtitleInfo.height = static_cast<uint32_t>(s.height);
  subtitleInfo.format = 0;
  subtitleInfo.faceCount = 0;
  subtitleInfo.arraySize = 0;
  subtitleInfo.mipCount = 0;
  subtitleInfo.sampleCount = 0;

  jobject localSubtitleSurface = nullptr;
  const XrResult subtitleResult =
      createSurfaceSwapchain(s.session, &subtitleInfo, &s.subtitleSwapchain, &localSubtitleSurface);
  if (XR_FAILED(subtitleResult) || localSubtitleSurface == nullptr) {
    LOGE("could not create the subtitle swapchain: %d", subtitleResult);
    s.subtitleSwapchain = XR_NULL_HANDLE;
    return true;
  }
  s.subtitleSurface = env->NewGlobalRef(localSubtitleSurface);
  LOGI("subtitle swapchain ready %dx%d", s.width, s.height);
  return true;
}

// Brings up passthrough the first time the viewer asks for it.
//
// Created lazily because most sessions never use it, and a running passthrough
// costs cameras and power even when nothing composites it.
bool EnsurePassthrough(Session& s) {
  if (s.passthroughStarted) return true;

  PFN_xrCreatePassthroughFB createPassthrough = nullptr;
  PFN_xrPassthroughStartFB startPassthrough = nullptr;
  PFN_xrCreatePassthroughLayerFB createLayer = nullptr;
  if (XR_FAILED(xrGetInstanceProcAddr(s.instance, "xrCreatePassthroughFB",
                                      reinterpret_cast<PFN_xrVoidFunction*>(&createPassthrough))) ||
      XR_FAILED(xrGetInstanceProcAddr(s.instance, "xrPassthroughStartFB",
                                      reinterpret_cast<PFN_xrVoidFunction*>(&startPassthrough))) ||
      XR_FAILED(xrGetInstanceProcAddr(s.instance, "xrCreatePassthroughLayerFB",
                                      reinterpret_cast<PFN_xrVoidFunction*>(&createLayer)))) {
    LOGE("passthrough entry points unavailable");
    return false;
  }

  if (s.passthrough == XR_NULL_HANDLE) {
    XrPassthroughCreateInfoFB info{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
    const XrResult created = createPassthrough(s.session, &info, &s.passthrough);
    if (XR_FAILED(created)) {
      LOGE("xrCreatePassthroughFB failed: %d", created);
      return false;
    }
  }
  if (s.passthroughLayer == XR_NULL_HANDLE) {
    XrPassthroughLayerCreateInfoFB info{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
    info.passthrough = s.passthrough;
    info.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
    info.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
    const XrResult created = createLayer(s.session, &info, &s.passthroughLayer);
    if (XR_FAILED(created)) {
      LOGE("xrCreatePassthroughLayerFB failed: %d", created);
      return false;
    }
  }
  const XrResult started = startPassthrough(s.passthrough);
  if (XR_FAILED(started)) {
    LOGE("xrPassthroughStartFB failed: %d", started);
    return false;
  }
  s.passthroughStarted = true;
  LOGI("passthrough started");
  return true;
}

// Stops passthrough when the viewer picks another background.
//
// Starting it without ever stopping it leaves the service running for the rest
// of the session: cameras and power spent on something nothing is compositing,
// and the reconstruction can still be faintly visible even though its layer is
// no longer submitted.
void PausePassthrough(Session& s) {
  if (!s.passthroughStarted || s.passthrough == XR_NULL_HANDLE) return;
  PFN_xrPassthroughPauseFB pausePassthrough = nullptr;
  if (XR_FAILED(xrGetInstanceProcAddr(s.instance, "xrPassthroughPauseFB",
                                      reinterpret_cast<PFN_xrVoidFunction*>(&pausePassthrough))) ||
      pausePassthrough == nullptr) {
    return;
  }
  const XrResult paused = pausePassthrough(s.passthrough);
  if (XR_SUCCEEDED(paused)) {
    s.passthroughStarted = false;
    LOGI("passthrough paused");
  } else {
    LOGE("xrPassthroughPauseFB failed: %d", paused);
  }
}

void PublishSurface(Session& s) {
  {
    std::lock_guard<std::mutex> lock(s.surfaceMutex);
    s.surfaceResolved = true;
  }
  s.surfaceReady.notify_all();
}

// Drains the event queue, driving the session state machine.
void PollEvents(Session& s) {
  XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
  while (true) {
    event = {XR_TYPE_EVENT_DATA_BUFFER};
    if (xrPollEvent(s.instance, &event) != XR_SUCCESS) break;
    if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
      // The viewer held the Meta button and recentred the headset. The screen
      // should come with them -- that gesture means "put things in front of
      // me", and leaving the picture where it was ignores the one request the
      // system passes through.
      LOGI("runtime recentre; moving the screen");
      s.recenterRequested.store(true);
      continue;
    }
    if (event.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) continue;

    const auto& changed = *reinterpret_cast<XrEventDataSessionStateChanged*>(&event);
    s.state = changed.state;
    LOGI("session state -> %d", static_cast<int>(s.state));

    if (s.state == XR_SESSION_STATE_READY) {
      XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
      beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      const XrResult begun = xrBeginSession(s.session, &beginInfo);
      if (XR_SUCCEEDED(begun)) {
        s.running = true;
        LOGI("session begun");
      } else {
        LOGE("xrBeginSession failed: %d", begun);
      }
    } else if (s.state == XR_SESSION_STATE_STOPPING) {
      xrEndSession(s.session);
      s.running = false;
      LOGI("session ended");
      // Deliberately NOT an exit. The runtime passes through STOPPING as a
      // matter of course, including moments after the session starts, so
      // quitting here killed the session after four frames. Leaving is
      // handled by the activity's own lifecycle instead, which is the thing
      // that actually knows the viewer has gone.
    } else if (s.state == XR_SESSION_STATE_EXITING || s.state == XR_SESSION_STATE_LOSS_PENDING) {
      s.quit = true;
    }
  }
}

void DispatchInput(JNIEnv* env, int action);

XrVector3f Add(XrVector3f a, XrVector3f b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f Sub(XrVector3f a, XrVector3f b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XrVector3f Scale(XrVector3f a, float k) { return {a.x * k, a.y * k, a.z * k}; }
float Dot(XrVector3f a, XrVector3f b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
XrVector3f Cross(XrVector3f a, XrVector3f b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
XrVector3f Normalize(XrVector3f a) {
  const float len = std::sqrt(Dot(a, a));
  return len > 1e-6f ? Scale(a, 1.0f / len) : XrVector3f{0.0f, 0.0f, -1.0f};
}
XrVector3f Rotate(XrQuaternionf q, XrVector3f v) {
  const XrVector3f u{q.x, q.y, q.z};
  const XrVector3f t = Scale(Cross(u, v), 2.0f);
  return Add(Add(v, Scale(t, q.w)), Cross(u, t));
}
// The rotation whose columns are the given orthonormal axes.
XrQuaternionf FromAxes(XrVector3f x, XrVector3f y, XrVector3f z) {
  XrQuaternionf q{};
  const float trace = x.x + y.y + z.z;
  if (trace > 0.0f) {
    const float k = 0.5f / std::sqrt(trace + 1.0f);
    q = {(y.z - z.y) * k, (z.x - x.z) * k, (x.y - y.x) * k, 0.25f / k};
  } else if (x.x > y.y && x.x > z.z) {
    const float k = 2.0f * std::sqrt(1.0f + x.x - y.y - z.z);
    q = {0.25f * k, (y.x + x.y) / k, (z.x + x.z) / k, (y.z - z.y) / k};
  } else if (y.y > z.z) {
    const float k = 2.0f * std::sqrt(1.0f + y.y - x.x - z.z);
    q = {(y.x + x.y) / k, 0.25f * k, (z.y + y.z) / k, (z.x - x.z) / k};
  } else {
    const float k = 2.0f * std::sqrt(1.0f + z.z - x.x - y.y);
    q = {(z.x + x.z) / k, (z.y + y.z) / k, 0.25f * k, (x.y - y.x) / k};
  }
  return q;
}

// The laser: where it points, what it is over, and what the trigger does.
//
// Hover moves the same focus the stick moves, so the highlight, the A button
// and the trigger all agree on which control is meant. The timeline is the
// one region that is not a button: pulling the trigger on it starts a drag
// that previews while held and seeks on release, as on the panel.
template <typename Activate>
void UpdatePointer(Session& s, JNIEnv* env, const Activate& activateFocus) {
  s.triggerHeldOnFocus = false;
  if (s.aimSpaces[0] == XR_NULL_HANDLE && s.aimSpaces[1] == XR_NULL_HANDLE) return;

  // Triggers first: the hand that pulls one takes the laser.
  bool triggerPressed = false;
  bool triggerReleased = false;
  bool triggerHeld = false;
  for (int hand = 0; hand < 2; ++hand) {
    XrActionStateGetInfo getInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    getInfo.action = s.triggerAction;
    getInfo.subactionPath = s.handPaths[hand];
    XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (XR_FAILED(xrGetActionStateBoolean(s.session, &getInfo, &state)) || state.isActive != XR_TRUE) continue;
    const bool down = state.currentState == XR_TRUE;
    const bool changed = state.changedSinceLastSync == XR_TRUE;
    if (down && changed) {
      s.activeHand = hand;
      triggerPressed = true;
    }
    if (hand == s.activeHand) {
      triggerHeld = down;
      if (!down && changed) triggerReleased = true;
    }
  }

  // Where the active hand points, in the space the bar lives in.
  s.pointerTracked = false;
  s.pointerOnOsd = false;
  const XrSpace aim = s.aimSpaces[s.activeHand];
  if (aim != XR_NULL_HANDLE && s.lastDisplayTime != 0) {
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    const XrSpaceLocationFlags needed = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if (XR_SUCCEEDED(xrLocateSpace(aim, s.space, s.lastDisplayTime, &location)) &&
        (location.locationFlags & needed) == needed) {
      s.pointerTracked = true;
      s.pointerOrigin = location.pose.position;
      // OpenXR aim poses point down their -Z axis.
      s.pointerDirection = Normalize(Rotate(location.pose.orientation, {0.0f, 0.0f, -1.0f}));
    }
  }

  // The bar is a quad facing +Z, so the hit is one plane intersection.
  float px = -1.0f;
  float py = -1.0f;
  const bool barUp = s.osdVisible.load() && s.osdSwapchain != XR_NULL_HANDLE && s.osdWidth > 0.0f;
  s.pointerLength = kBeamFreeLengthMeters;
  if (s.pointerTracked && barUp && std::fabs(s.pointerDirection.z) > 1e-4f) {
    const float t = (s.osdCentre.z - s.pointerOrigin.z) / s.pointerDirection.z;
    if (t > 0.0f) {
      const XrVector3f hit = Add(s.pointerOrigin, Scale(s.pointerDirection, t));
      const float u = (hit.x - s.osdCentre.x) / s.osdWidth + 0.5f;
      const float v = 0.5f - (hit.y - s.osdCentre.y) / s.osdHeight;
      px = u * static_cast<float>(kOsdPixelWidth);
      py = v * static_cast<float>(kOsdPixelHeight);
      if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
        s.pointerOnOsd = true;
        s.pointerLength = t;
      }
    }
  }

  // What is under it.
  int region = -1;
  float timelineLeft = 0.0f;
  float timelineRight = 0.0f;
  {
    std::lock_guard<std::mutex> lock(s.hitMutex);
    for (const HitRegion& r : s.hitRegions) {
      if (r.id == kRegionTimeline) {
        timelineLeft = r.left;
        timelineRight = r.right;
      }
      if (s.pointerOnOsd && px >= r.left && px <= r.right && py >= r.top && py <= r.bottom) region = r.id;
    }
  }
  const auto timelineFraction = [&]() {
    if (timelineRight <= timelineLeft) return 0.0f;
    return std::clamp((px - timelineLeft) / (timelineRight - timelineLeft), 0.0f, 1.0f);
  };

  // A drag keeps going wherever the laser wanders, as a mouse drag does, and
  // only the release decides.
  if (s.dragging) {
    if (px >= 0.0f || s.pointerOnOsd) {
      s.lastScrub = static_cast<int>(timelineFraction() * kInputFractionScale + 0.5f);
    }
    // The preview redraws the bar on this thread, so it is rationed: every
    // frame would stall the frame loop. The release below always uses the
    // latest position, so nothing is lost.
    const auto now = std::chrono::steady_clock::now();
    if (s.lastScrub != s.lastScrubSent && now - s.lastScrubTime >= std::chrono::milliseconds(40)) {
      s.lastScrubSent = s.lastScrub;
      s.lastScrubTime = now;
      DispatchInput(env, kInputScrubBase + s.lastScrub);
    }
    if (triggerReleased || !triggerHeld) {
      s.dragging = false;
      if (s.lastScrub >= 0) DispatchInput(env, kInputSeekToBase + s.lastScrub);
      s.lastScrub = -1;
      s.lastScrubSent = -1;
    }
    s.hoverRegion = kRegionTimeline;
    return;
  }

  if (region != s.hoverRegion) {
    s.hoverRegion = region;
    if (region >= 0 && region < kButtonCount && region != s.uiFocus.load()) {
      s.uiFocus.store(region);
      DispatchInput(env, kInputFocusBase + region);
    }
  }

  // Resting on the bar is using it: it must not vanish under the cursor.
  const auto now = std::chrono::steady_clock::now();
  if (s.pointerOnOsd && now - s.lastKeepAlive > std::chrono::milliseconds(1500)) {
    s.lastKeepAlive = now;
    DispatchInput(env, kInputKeepAlive);
  }

  if (triggerPressed) {
    if (!barUp) {
      // Any button brings the bar back; the first pull only shows it.
      DispatchInput(env, kInputShowBar);
    } else if (region == kRegionTimeline) {
      s.dragging = true;
      s.lastScrub = static_cast<int>(timelineFraction() * kInputFractionScale + 0.5f);
      s.lastScrubSent = s.lastScrub;
      s.lastScrubTime = std::chrono::steady_clock::now();
      DispatchInput(env, kInputScrubBase + s.lastScrub);
    } else if (region >= 0 && region < kButtonCount) {
      activateFocus(region);
    }
  }
  // Holding the trigger on a seek control repeats, as holding A does.
  s.triggerHeldOnFocus = triggerHeld && region >= 0 && region == s.uiFocus.load();
}

// Reads the controllers once per frame and reports button edges.
//
// Only while focused: an unfocused session still syncs, but the runtime is
// giving the controllers to the system menu, and a stray press there must not
// reach playback.
void PollInput(Session& s, JNIEnv* env) {
  if (!s.actionsAttached || s.state != XR_SESSION_STATE_FOCUSED) return;

  XrActiveActionSet active{s.actionSet, XR_NULL_PATH};
  XrActionsSyncInfo syncInfo{XR_TYPE_ACTIONS_SYNC_INFO};
  syncInfo.countActiveActionSets = 1;
  syncInfo.activeActionSets = &active;
  if (XR_FAILED(xrSyncActions(s.session, &syncInfo))) return;

  const auto readBoolean = [&](XrAction action) {
    XrActionStateGetInfo getInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    getInfo.action = action;
    XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (XR_FAILED(xrGetActionStateBoolean(s.session, &getInfo, &state))) {
      state.isActive = XR_FALSE;
      state.currentState = XR_FALSE;
      state.changedSinceLastSync = XR_FALSE;
    }
    return state;
  };
  const auto pressed = [&](XrAction action) {
    const XrActionStateBoolean state = readBoolean(action);
    // changedSinceLastSync is what makes this a press rather than a hold.
    return state.isActive == XR_TRUE && state.currentState == XR_TRUE && state.changedSinceLastSync == XR_TRUE;
  };

  // Pressing a control, by A on the focused one or by the trigger on the one
  // under the laser. One path, so the two can never disagree about what a
  // control does.
  const auto activateFocus = [&](int focus) {
    if (focus == kButtonPlayPause) {
      DispatchInput(env, kInputPlayPause);
    } else if (focus == kButtonSeekBack) {
      DispatchInput(env, kInputSeekBackward);
    } else if (focus == kButtonSeekForward) {
      DispatchInput(env, kInputSeekForward);
    } else if (focus == kButtonTilt) {
      const bool next = !s.tiltFree.load();
      s.tiltFree.store(next);
      // Applied at once, so the effect of the toggle is visible rather than
      // waiting for the next recentre to reveal it.
      s.recenterRequested.store(true);
      DispatchInput(env, kInputTiltBase + (next ? 1 : 0));
    } else if (focus == kButtonScreen) {
      const int next = (s.screenPreset.load() + 1) % kScreenPresetCount;
      s.screenPreset.store(next);
      DispatchInput(env, kInputScreenBase + next);
    } else if (focus == kButtonBackToPanel) {
      DispatchInput(env, kInputExit);
    } else if (focus == kButtonBackground) {
      const int next = (s.background.load() + 1) % 3;
      // Passthrough has to be running before it can be composited; falling
      // back to black is better than a frame of nothing.
      if (static_cast<Background>(next) == Background::Passthrough) {
        if (EnsurePassthrough(s)) {
          s.background.store(next);
          DispatchInput(env, kInputBackgroundBase + next);
        } else {
          s.background.store(static_cast<int>(Background::Black));
          DispatchInput(env, kInputBackgroundBase + static_cast<int>(Background::Black));
        }
      } else {
        // Leaving passthrough stops it rather than merely hiding it.
        PausePassthrough(s);
        s.background.store(next);
        DispatchInput(env, kInputBackgroundBase + next);
      }
    } else {
      DispatchInput(env, kInputPlayPause);
    }
  };
  if (pressed(s.playPauseAction)) activateFocus(s.uiFocus.load());
  if (pressed(s.exitAction)) DispatchInput(env, kInputExit);

  UpdatePointer(s, env, activateFocus);

  // Holding the button down on a seek control keeps seeking, slowly at first
  // and then faster. A film is hours long and a step is seconds, so crossing
  // one a press at a time is absurd; the ramp means a short hold still moves a
  // little and a long one travels.
  {
    const XrActionStateBoolean activate = readBoolean(s.playPauseAction);
    const bool held = (activate.isActive == XR_TRUE && activate.currentState == XR_TRUE) || s.triggerHeldOnFocus;
    const int focus = s.uiFocus.load();
    const bool onSeek = focus == kButtonSeekBack || focus == kButtonSeekForward;
    const auto now = std::chrono::steady_clock::now();

    if (!held || !onSeek) {
      s.holdStart = now;
      s.lastRepeat = now;
    } else {
      constexpr auto kFirstRepeatDelay = std::chrono::milliseconds(450);
      constexpr auto kSlowestRepeat = std::chrono::milliseconds(280);
      constexpr auto kFastestRepeat = std::chrono::milliseconds(60);
      // How long a hold takes to reach full speed.
      constexpr float kRampMs = 2200.0f;

      const auto heldFor = std::chrono::duration_cast<std::chrono::milliseconds>(now - s.holdStart);
      if (heldFor >= kFirstRepeatDelay) {
        const float ramp = std::min(1.0f, (heldFor.count() - kFirstRepeatDelay.count()) / kRampMs);
        const auto interval = std::chrono::milliseconds(static_cast<long>(
            kSlowestRepeat.count() + (kFastestRepeat.count() - kSlowestRepeat.count()) * ramp));
        if (now - s.lastRepeat >= interval) {
          DispatchInput(env, focus == kButtonSeekForward ? kInputSeekForward : kInputSeekBackward);
          s.lastRepeat = now;
        }
      }
    }
  }
  // Handled here rather than through Dart: it moves the screen, which is this
  // side's business entirely and should not wait on a round trip.
  if (pressed(s.recenterAction)) s.recenterRequested.store(true);
  if (pressed(s.stereoAction)) {
    const int next = (s.stereoMode.load() + 1) % kStereoLayoutCount;
    s.stereoMode.store(next);
    LOGI("stereo mode -> %d", next);
    DispatchInput(env, kInputStereoModeBase + next);
  }

  XrActionStateGetInfo seekInfo{XR_TYPE_ACTION_STATE_GET_INFO};
  seekInfo.action = s.seekAction;
  XrActionStateVector2f seek{XR_TYPE_ACTION_STATE_VECTOR2F};
  if (XR_SUCCEEDED(xrGetActionStateVector2f(s.session, &seekInfo, &seek)) && seek.isActive == XR_TRUE) {
    // Generous deadzone: a thumb resting on the stick should not scrub the
    // film, and the edge latch means one push is one move however long it
    // is held.
    constexpr float kDeadzone = 0.6f;
    const int horizontal = seek.currentState.x > kDeadzone ? 1 : (seek.currentState.x < -kDeadzone ? -1 : 0);
    const int vertical = seek.currentState.y > kDeadzone ? 1 : (seek.currentState.y < -kDeadzone ? -1 : 0);

    // Vertical does nothing: there is no focused/unfocused mode to switch
    // between now that every control lives in the bar.
    s.lastSeekVertical = vertical;

    // One step per push. Six controls is a short row, and a stick that
    // repeats through it overshoots more often than it saves time; the
    // repeat belongs on the seek controls, where there is actually distance
    // to cover.
    if (horizontal != s.lastSeekDirection) {
      if (horizontal != 0) {
        const int focus = s.uiFocus.load();
        const int next = (focus + (horizontal > 0 ? 1 : kButtonCount - 1)) % kButtonCount;
        s.uiFocus.store(next);
        DispatchInput(env, kInputFocusBase + next);
      }
      s.lastSeekDirection = horizontal;
    }
  }
}

void SubmitFrame(Session& s) {
  XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
  XrFrameState frameState{XR_TYPE_FRAME_STATE};
  if (XR_FAILED(xrWaitFrame(s.session, &waitInfo, &frameState))) return;
  s.lastDisplayTime = frameState.predictedDisplayTime;

  XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
  if (XR_FAILED(xrBeginFrame(s.session, &beginInfo))) return;

  // Done here because it needs a predicted display time, and the first one
  // places the screen where the viewer is actually looking when playback
  // starts rather than at the raw LOCAL origin.
  // The request is only consumed once it has actually been honoured; until
  // then it rides along to the next frame.
  if (s.recenterRequested.load() && RecenterScreen(s, frameState.predictedDisplayTime)) {
    s.recenterRequested.store(false);
  }
  if (s.refreshRatePending.exchange(false)) ApplyRefreshRateForContent(s);

  // An Android Surface producer -- Canvas, MediaCodec, anything -- writes with
  // the origin at the top left, while the compositor samples from the bottom
  // left. Without this the picture arrives flipped top to bottom, which reads
  // as upside down *and* mirrored.
  XrCompositionLayerImageLayoutFB imageLayout{XR_TYPE_COMPOSITION_LAYER_IMAGE_LAYOUT_FB};
  imageLayout.flags = XR_COMPOSITION_LAYER_IMAGE_LAYOUT_VERTICAL_FLIP_BIT_FB;

  // Sharpening costs nothing here and helps: the picture is sampled onto a
  // curved surface some way off, which softens it, and video is exactly the
  // content this is meant for. Chained ahead of the layout so both reach the
  // layer.
  // Sharpening is off by default. It is not the uniform, free quality win it
  // looks like: on a Quest 3 it brightens a disc in the middle of the layer,
  // lifting blacks to grey inside a circle that follows the head. Watching a
  // dark film through a washed-out porthole is far worse than a slightly soft
  // picture. Re-enable per session with
  //   adb shell setprop debug.plezy.xr.sharpen 1
  // if a future runtime applies it evenly.
  XrCompositionLayerSettingsFB layerSettings{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
  layerSettings.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
  layerSettings.next = &imageLayout;

  // A 3D film packs both eyes into one frame, so each eye is shown the half
  // meant for it: same geometry, same swapchain, different source rectangle.
  // This needs no extension -- eyeVisibility is core OpenXR -- and no second
  // decode, which is what makes 3D nearly free here.
  const int stereoLayout = s.stereoMode.load();
  const StereoMode stereo = StereoOf(stereoLayout);

  // The part of the swapchain that holds picture. All of it for the
  // mediacodec vo; for a GL vo, the rectangle mpv fitted the film into, so
  // its bars are cropped away rather than shown as part of the screen.
  float frameAspect = s.contentAspect.load();
  if (!(frameAspect > 0.2f && frameAspect < 8.0f)) frameAspect = kScreenAspectRatio;
  XrRect2Di picture{{0, 0}, {s.width, s.height}};
  if (s.contentLetterboxed.load()) {
    const float swapchainAspect = static_cast<float>(s.width) / static_cast<float>(s.height);
    if (frameAspect > swapchainAspect) {
      const int32_t h = static_cast<int32_t>(static_cast<float>(s.width) / frameAspect + 0.5f);
      picture = {{0, (s.height - h) / 2}, {s.width, h}};
    } else {
      const int32_t w = static_cast<int32_t>(static_cast<float>(s.height) * frameAspect + 0.5f);
      picture = {{(s.width - w) / 2, 0}, {w, s.height}};
    }
  }

  // What one eye sees. Half-width SBS and half-height TB squeeze each eye's
  // view into half the frame and are meant to be shown at the frame's own
  // shape; full-width SBS (e.g. 3840x1080) and full-height TB carry each
  // eye at its true size, so the shape halves. Real films are never as wide
  // as 2.6:1 per eye or as tall as 1.2:1, which is what tells them apart.
  float eyeAspect = frameAspect;
  if (stereo == StereoMode::SideBySide && frameAspect > 2.6f) eyeAspect = frameAspect / 2.0f;
  if (stereo == StereoMode::TopBottom && frameAspect < 1.2f) eyeAspect = frameAspect * 2.0f;

  XrRect2Di leftRect = picture;
  XrRect2Di rightRect = leftRect;
  switch (stereo) {
    case StereoMode::SideBySide:
      leftRect.extent.width = picture.extent.width / 2;
      rightRect = leftRect;
      rightRect.offset.x += picture.extent.width / 2;
      break;
    case StereoMode::TopBottom:
      leftRect.extent.height = picture.extent.height / 2;
      rightRect = leftRect;
      rightRect.offset.y += picture.extent.height / 2;
      break;
    case StereoMode::Mono:
      break;
  }
  if (EyesSwapped(stereoLayout)) std::swap(leftRect, rightRect);

  XrCompositionLayerCylinderKHR cylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
  cylinder.next = g_debug.sharpen ? static_cast<const void*>(&layerSettings) : static_cast<const void*>(&imageLayout);
  cylinder.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
  cylinder.space = s.space;
  cylinder.eyeVisibility = stereo == StereoMode::Mono ? XR_EYE_VISIBILITY_BOTH : XR_EYE_VISIBILITY_LEFT;
  cylinder.subImage.swapchain = s.swapchain;
  cylinder.subImage.imageRect = leftRect;
  cylinder.subImage.imageArrayIndex = 0;
  // The cylinder is centred on the viewer, so the screen sits one radius away
  // along -Z and every point of it is the same distance from the eyes.
  cylinder.pose.orientation.w = 1.0f;
  cylinder.pose.position = {0.0f, kScreenHeightOffsetMeters, 0.0f};
  const ScreenPreset& preset = kScreenPresets[s.screenPreset.load() % kScreenPresetCount];
  // A property overrides the preset, so a number can still be dialled in by
  // hand while tuning without disturbing what the buttons offer.
  const float screenDistance = g_debug.screenDistance > 0.0f ? g_debug.screenDistance : preset.distanceMeters;
  const float screenAngle = g_debug.screenAngleDegrees > 0.0f ? g_debug.screenAngleDegrees : preset.angleDegrees;
  cylinder.radius = screenDistance;
  // The preset describes a 16:9 screen. The film takes its own shape inside
  // that frame, the way a cinema masks its screen: wider films keep the full
  // width and lose height, narrower ones keep the full height and lose width.
  // Either way it lands exactly where mpv's letterboxed layout would have put
  // it, which is what keeps the subtitle plane (still the full 16:9 frame)
  // lined up with the picture.
  const float frameAngle = screenAngle / 57.29578f;
  cylinder.centralAngle = eyeAspect >= kScreenAspectRatio ? frameAngle : frameAngle * eyeAspect / kScreenAspectRatio;
  cylinder.aspectRatio = eyeAspect;

  // The control bar, composited over the film. Later layers draw on top, so
  // the order here is what puts it in front rather than behind.
  XrCompositionLayerImageLayoutFB osdLayout{XR_TYPE_COMPOSITION_LAYER_IMAGE_LAYOUT_FB};
  osdLayout.flags = XR_COMPOSITION_LAYER_IMAGE_LAYOUT_VERTICAL_FLIP_BIT_FB;

  XrCompositionLayerQuad osd{XR_TYPE_COMPOSITION_LAYER_QUAD};
  osd.next = &osdLayout;
  // Unpremultiplied: Canvas hands back straight alpha, and claiming it is
  // premultiplied darkens every edge in the bar.
  osd.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                   XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
  osd.space = s.space;
  osd.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  osd.subImage.swapchain = s.osdSwapchain;
  osd.subImage.imageRect.offset = {0, 0};
  osd.subImage.imageRect.extent = {kOsdPixelWidth, kOsdPixelHeight};
  osd.subImage.imageArrayIndex = 0;
  osd.pose.orientation.w = 1.0f;
  // The bar keeps its distance relative to the screen, so moving the screen
  // does not leave it stranded in front of or behind the film.
  const float screenScale = screenDistance / kScreenRadiusMeters;
  const float osdBase = g_debug.osdDistance > 0.0f ? g_debug.osdDistance : kOsdDistanceMeters;
  osd.pose.position = {0.0f, kOsdHeightOffsetMeters * screenScale, -osdBase * screenScale};
  osd.size = {kOsdWidthMeters * screenScale, kOsdWidthMeters * screenScale * kOsdPixelHeight / kOsdPixelWidth};
  s.osdCentre = osd.pose.position;
  s.osdWidth = osd.size.width;
  s.osdHeight = osd.size.height;

  // The laser, from the controller to the bar, turned about its own length
  // to face the viewer as squarely as a line can. A quad has no thickness,
  // so this is what keeps it from vanishing edge-on.
  XrCompositionLayerQuad beam{XR_TYPE_COMPOSITION_LAYER_QUAD};
  beam.next = &osdLayout;
  beam.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                    XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
  beam.space = s.space;
  beam.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  beam.subImage.swapchain = s.beamSwapchain;
  beam.subImage.imageRect = {{0, 0}, {kBeamPixelWidth, kBeamPixelHeight}};
  beam.pose.orientation.w = 1.0f;
  XrCompositionLayerQuad cursor = beam;
  cursor.subImage.swapchain = s.cursorSwapchain;
  cursor.subImage.imageRect = {{0, 0}, {kCursorPixelSize, kCursorPixelSize}};
  if (s.pointerTracked) {
    const XrVector3f d = s.pointerDirection;
    const float length = s.pointerLength;
    const XrVector3f centre = Add(s.pointerOrigin, Scale(d, length * 0.5f));
    // The viewer sits at this space's origin: recentring puts it there.
    const XrVector3f toEye = Scale(centre, -1.0f);
    XrVector3f z = Sub(toEye, Scale(d, Dot(toEye, d)));
    if (Dot(z, z) < 1e-8f) z = {0.0f, 0.0f, 1.0f};
    z = Normalize(z);
    const XrVector3f x = Normalize(Cross(d, z));
    z = Cross(x, d);
    beam.pose.orientation = FromAxes(x, d, z);
    beam.pose.position = centre;
    beam.size = {kBeamWidthMeters * screenScale, length};
    // Just proud of the bar, so it is never buried in it.
    cursor.pose.position = Add(s.pointerOrigin, Scale(d, length));
    cursor.pose.position.z += 0.004f;
    cursor.size = {kCursorSizeMeters * screenScale, kCursorSizeMeters * screenScale};
  }


  // The right eye's half, when there is one. A copy of the left layer with the
  // other rectangle and the other eye.
  XrCompositionLayerCylinderKHR cylinderRight = cylinder;
  cylinderRight.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;
  cylinderRight.subImage.imageRect = rightRect;

  // Same cylinder as the picture, so a subtitle sits exactly where mpv drew
  // it relative to the frame. Alpha-blended, since the plane is transparent
  // everywhere there is no text.
  XrCompositionLayerImageLayoutFB subtitleLayout{XR_TYPE_COMPOSITION_LAYER_IMAGE_LAYOUT_FB};
  subtitleLayout.flags = XR_COMPOSITION_LAYER_IMAGE_LAYOUT_VERTICAL_FLIP_BIT_FB;

  // Added to the picture rather than blended over it.
  //
  // mpv's OSD plane is not transparent where there is no text: this fork fills
  // the letterbox margins with opaque black on purpose, because a transparent
  // margin scans out as the compositor's background and some TV pipelines
  // render that as grey bars in HDR. Correct on a television, where the plane
  // sits directly over the video; wrong here, where it is a separate layer and
  // those margins paint black bars across the film whenever a subtitle is on
  // screen.
  //
  // Additive compositing makes black contribute nothing, so the margins vanish
  // and the text still lands. The cost is that the dark outline around
  // subtitles stops darkening -- text is slightly less crisp against bright
  // scenes -- which is a far better trade than bars appearing and disappearing
  // with every line of dialogue.
  XrCompositionLayerAlphaBlendFB subtitleBlend{XR_TYPE_COMPOSITION_LAYER_ALPHA_BLEND_FB};
  subtitleBlend.srcFactorColor = XR_BLEND_FACTOR_ONE_FB;
  subtitleBlend.dstFactorColor = XR_BLEND_FACTOR_ONE_FB;
  subtitleBlend.srcFactorAlpha = XR_BLEND_FACTOR_ONE_FB;
  subtitleBlend.dstFactorAlpha = XR_BLEND_FACTOR_ONE_FB;
  subtitleBlend.next = &subtitleLayout;

  XrCompositionLayerCylinderKHR subtitles = cylinder;
  // The full frame, not the film's shape: mpv lays subtitles out over the
  // whole surface, sometimes in the bars below a wide film.
  subtitles.centralAngle = frameAngle;
  subtitles.aspectRatio = kScreenAspectRatio;
  // Radius scales distance and height together, so the angles -- what the
  // eye reads as size and position -- are unchanged.
  if (stereo != StereoMode::Mono) subtitles.radius = cylinder.radius * kStereoSubtitleDepthFactor;
  subtitles.next = &subtitleBlend;
  subtitles.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
  subtitles.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  subtitles.subImage.swapchain = s.subtitleSwapchain;
  subtitles.subImage.imageRect.offset = {0, 0};
  subtitles.subImage.imageRect.extent = {s.width, s.height};

  const bool showSubtitles = s.subtitleSwapchain != XR_NULL_HANDLE;
  const bool showOsd = s.osdSwapchain != XR_NULL_HANDLE && s.osdVisible.load();
  const bool isStereo = stereo != StereoMode::Mono;
  const Background background = static_cast<Background>(s.background.load());

  // The room, composited under everything else. Layer order is what puts it
  // behind the screen rather than over it.
  XrCompositionLayerPassthroughFB passthroughLayer{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
  passthroughLayer.layerHandle = s.passthroughLayer;
  passthroughLayer.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
  passthroughLayer.space = XR_NULL_HANDLE;

  // The starfield, wrapped right around the viewer. Radius 0 means infinitely
  // far, so it never moves as they lean and reads as sky rather than wallpaper.
  XrCompositionLayerImageLayoutFB starLayout{XR_TYPE_COMPOSITION_LAYER_IMAGE_LAYOUT_FB};
  starLayout.flags = XR_COMPOSITION_LAYER_IMAGE_LAYOUT_VERTICAL_FLIP_BIT_FB;

  XrCompositionLayerEquirect2KHR starfield{XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR};
  starfield.next = &starLayout;
  starfield.layerFlags = 0;
  starfield.space = s.space;
  starfield.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  starfield.subImage.swapchain = s.starfieldSwapchain;
  starfield.subImage.imageRect.offset = {0, 0};
  starfield.subImage.imageRect.extent = {kStarfieldWidth, kStarfieldHeight};
  starfield.subImage.imageArrayIndex = 0;
  starfield.pose.orientation.w = 1.0f;
  starfield.radius = 0.0f;
  starfield.centralHorizontalAngle = 6.2831853f;
  starfield.upperVerticalAngle = 1.5707963f;
  starfield.lowerVerticalAngle = -1.5707963f;

  const bool showPassthrough = background == Background::Passthrough && s.passthroughLayer != XR_NULL_HANDLE;
  const bool showStarfield = background == Background::Space && s.starfieldSwapchain != XR_NULL_HANDLE;

  const XrCompositionLayerBaseHeader* layers[8];
  uint32_t layerCount = 0;
  if (showPassthrough) layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&passthroughLayer);
  if (showStarfield) layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&starfield);
  if (!g_debug.noVideoLayer) layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&cylinder);
  if (isStereo) layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&cylinderRight);
  if (showSubtitles) layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&subtitles);
  if (showOsd) layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&osd);
  // Only while the bar is up: during the film the laser is noise.
  const bool showBeam = showOsd && s.pointerTracked && s.beamSwapchain != XR_NULL_HANDLE;
  if (showBeam) layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&beam);
  if (showBeam && s.pointerOnOsd && s.cursorSwapchain != XR_NULL_HANDLE) {
    layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&cursor);
  }

  XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
  endInfo.displayTime = frameState.predictedDisplayTime;
  endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  // shouldRender is false while the session is visible but occluded (the system
  // menu is up); submitting no layers then is what the spec asks for.
  endInfo.layerCount = frameState.shouldRender ? layerCount : 0;
  endInfo.layers = frameState.shouldRender ? layers : nullptr;
  xrEndFrame(s.session, &endInfo);
}

// Tells Kotlin the session is over so the activity can finish and give the
// viewer back to the panel. Without this the frame loop stops while the
// activity stays up showing nothing, and the only way out is killing the app.
void NotifySessionEnded(JNIEnv* env) {
  Session& s = g_session;
  if (s.sessionClass == nullptr || s.onSessionEndedMethod == nullptr) return;
  env->CallStaticVoidMethod(s.sessionClass, s.onSessionEndedMethod);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void DispatchInput(JNIEnv* env, int action) {
  Session& s = g_session;
  if (s.sessionClass == nullptr || s.onInputMethod == nullptr) {
    LOGE("input %d dropped: the session class was never cached", action);
    return;
  }
  LOGI("input %d", action);
  env->CallStaticVoidMethod(s.sessionClass, s.onInputMethod, static_cast<jint>(action));
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void RunSession(Session& s) {
  JNIEnv* env = nullptr;
  if (s.vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
    LOGE("could not attach the session thread to the VM");
    PublishSurface(s);
    return;
  }

  const bool ready = InitializeLoader(s.vm, s.activity) && CreateEgl(s) && CreateInstanceAndSystem(s) &&
                     CreateSession(s) && CreateSurfaceSwapchain(s, env);
  // Input is not fatal: a viewer can still watch without the controllers, so a
  // failure here logs and leaves the screen running.
  if (ready) {
    CreateInput(s);
    // Dart usually knows the frame rate before the viewer moves playback to
    // the big screen, so honour whatever arrived first.
    if (s.contentFps.load() > 0.0f) s.refreshRatePending.store(true);
  }
  // Unblocks the caller whether or not setup worked; a null surface is how it
  // learns that it failed.
  PublishSurface(s);

  if (ready) {
    LOGI("entering frame loop");
    uint64_t frames = 0;
    while (!s.quit) {
      PollEvents(s);
      if (s.running) {
        PollInput(s, env);
        SubmitFrame(s);
        if (++frames % 300 == 0) LOGI("submitted %llu frames", static_cast<unsigned long long>(frames));
      } else {
        // Idle until the runtime moves the session to READY.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    }
    LOGI("frame loop finished after %llu frames", static_cast<unsigned long long>(frames));
  }

  if (s.running) xrEndSession(s.session);
  PausePassthrough(s);
  if (s.passthroughLayer != XR_NULL_HANDLE) {
    PFN_xrDestroyPassthroughLayerFB destroyLayer = nullptr;
    if (XR_SUCCEEDED(xrGetInstanceProcAddr(s.instance, "xrDestroyPassthroughLayerFB",
                                           reinterpret_cast<PFN_xrVoidFunction*>(&destroyLayer))) &&
        destroyLayer != nullptr) {
      destroyLayer(s.passthroughLayer);
    }
    s.passthroughLayer = XR_NULL_HANDLE;
  }
  if (s.passthrough != XR_NULL_HANDLE) {
    PFN_xrDestroyPassthroughFB destroyPassthrough = nullptr;
    if (XR_SUCCEEDED(xrGetInstanceProcAddr(s.instance, "xrDestroyPassthroughFB",
                                           reinterpret_cast<PFN_xrVoidFunction*>(&destroyPassthrough))) &&
        destroyPassthrough != nullptr) {
      destroyPassthrough(s.passthrough);
    }
    s.passthrough = XR_NULL_HANDLE;
  }
  if (s.subtitleSwapchain != XR_NULL_HANDLE) xrDestroySwapchain(s.subtitleSwapchain);
  s.subtitleSwapchain = XR_NULL_HANDLE;
  if (s.starfieldSwapchain != XR_NULL_HANDLE) xrDestroySwapchain(s.starfieldSwapchain);
  s.starfieldSwapchain = XR_NULL_HANDLE;
  if (s.beamSwapchain != XR_NULL_HANDLE) xrDestroySwapchain(s.beamSwapchain);
  if (s.cursorSwapchain != XR_NULL_HANDLE) xrDestroySwapchain(s.cursorSwapchain);
  s.beamSwapchain = XR_NULL_HANDLE;
  s.cursorSwapchain = XR_NULL_HANDLE;
  for (XrSpace& aim : s.aimSpaces) {
    if (aim != XR_NULL_HANDLE) xrDestroySpace(aim);
    aim = XR_NULL_HANDLE;
  }
  s.pointerTracked = false;
  s.pointerOnOsd = false;
  s.dragging = false;
  s.hoverRegion = -1;
  s.lastDisplayTime = 0;
  if (s.actionSet != XR_NULL_HANDLE) xrDestroyActionSet(s.actionSet);
  if (s.osdSwapchain != XR_NULL_HANDLE) xrDestroySwapchain(s.osdSwapchain);
  if (s.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(s.swapchain);
  if (s.viewSpace != XR_NULL_HANDLE) xrDestroySpace(s.viewSpace);
  if (s.localSpace != XR_NULL_HANDLE) xrDestroySpace(s.localSpace);
  if (s.space != XR_NULL_HANDLE) xrDestroySpace(s.space);
  s.viewSpace = XR_NULL_HANDLE;
  s.localSpace = XR_NULL_HANDLE;
  if (s.session != XR_NULL_HANDLE) xrDestroySession(s.session);
  if (s.instance != XR_NULL_HANDLE) xrDestroyInstance(s.instance);
  DestroyEgl(s);
  if (s.subtitleSurface != nullptr) env->DeleteGlobalRef(s.subtitleSurface);
  s.subtitleSurface = nullptr;
  if (s.starfieldSurface != nullptr) env->DeleteGlobalRef(s.starfieldSurface);
  s.starfieldSurface = nullptr;
  if (s.osdSurface != nullptr) env->DeleteGlobalRef(s.osdSurface);
  if (s.surface != nullptr) env->DeleteGlobalRef(s.surface);
  if (s.activity != nullptr) env->DeleteGlobalRef(s.activity);
  s.osdSurface = nullptr;
  s.osdSwapchain = XR_NULL_HANDLE;
  s.surface = nullptr;
  s.activity = nullptr;
  s.instance = XR_NULL_HANDLE;
  s.session = XR_NULL_HANDLE;
  s.swapchain = XR_NULL_HANDLE;
  s.space = XR_NULL_HANDLE;
  NotifySessionEnded(env);
  s.vm->DetachCurrentThread();
  LOGI("session torn down");
}

}  // namespace

extern "C" JNIEXPORT jobject JNICALL Java_com_edde746_plezy_xr_ImmersiveSession_nativeStart(
    JNIEnv* env, jclass, jobject activity, jint width, jint height) {
  Session& s = g_session;
  if (s.thread.joinable()) {
    LOGW("a session is already running");
    return nullptr;
  }
  g_debug.Load();
  env->GetJavaVM(&s.vm);
  s.activity = env->NewGlobalRef(activity);
  if (s.sessionClass == nullptr) {
    jclass local = env->FindClass("com/edde746/plezy/xr/ImmersiveSession");
    if (local != nullptr) {
      s.sessionClass = static_cast<jclass>(env->NewGlobalRef(local));
      s.onSessionEndedMethod = env->GetStaticMethodID(s.sessionClass, "onSessionEndedFromNative", "()V");
      // A missing method leaves a NoSuchMethodError pending, and the next JNI
      // call aborts the process rather than reporting it. Clear it and carry
      // on without the callback: the film is still watchable.
      if (env->ExceptionCheck()) {
        env->ExceptionClear();
        s.onSessionEndedMethod = nullptr;
        LOGE("onSessionEndedFromNative missing; is it kept from R8?");
      }
      s.onInputMethod = env->GetStaticMethodID(s.sessionClass, "onInputFromNative", "(I)V");
      if (env->ExceptionCheck()) {
        env->ExceptionClear();
        s.onInputMethod = nullptr;
        LOGE("onInputFromNative missing; is it kept from R8?");
      }
      env->DeleteLocalRef(local);
    } else {
      env->ExceptionClear();
      LOGE("could not cache ImmersiveSession; input and exit will not be reported");
    }
  }
  s.width = width;
  s.height = height;
  s.quit = false;
  s.surfaceResolved = false;
  s.surface = nullptr;
  s.thread = std::thread([&s]() { RunSession(s); });

  std::unique_lock<std::mutex> lock(s.surfaceMutex);
  s.surfaceReady.wait(lock, [&s]() { return s.surfaceResolved; });
  return s.surface;  // null when setup failed
}

extern "C" JNIEXPORT jobject JNICALL
Java_com_edde746_plezy_xr_ImmersiveSession_nativeOsdSurface(JNIEnv*, jclass) {
  return g_session.osdSurface;
}

extern "C" JNIEXPORT jobject JNICALL
Java_com_edde746_plezy_xr_ImmersiveSession_nativeStarfieldSurface(JNIEnv*, jclass) {
  return g_session.starfieldSurface;
}

extern "C" JNIEXPORT jobject JNICALL
Java_com_edde746_plezy_xr_ImmersiveSession_nativeSubtitleSurface(JNIEnv*, jclass) {
  return g_session.subtitleSurface;
}

extern "C" JNIEXPORT void JNICALL
Java_com_edde746_plezy_xr_ImmersiveSession_nativeSetContentFps(JNIEnv*, jclass, jfloat fps) {
  g_session.contentFps.store(static_cast<float>(fps));
  // Applied on the session thread: the refresh request belongs with the frame
  // loop, and this may arrive before the session exists at all.
  g_session.refreshRatePending.store(true);
}

// Where the bar's controls are, as [id, left, top, right, bottom] quintets in
// OSD pixels. Sent by Kotlin every time it draws the bar.
extern "C" JNIEXPORT void JNICALL
Java_com_edde746_plezy_xr_ImmersiveSession_nativeSetOsdHitRegions(JNIEnv* env, jclass, jfloatArray regions) {
  if (regions == nullptr) return;
  const jsize count = env->GetArrayLength(regions);
  std::vector<float> values(static_cast<size_t>(count));
  env->GetFloatArrayRegion(regions, 0, count, values.data());
  std::vector<HitRegion> parsed;
  for (jsize i = 0; i + 4 < count; i += 5) {
    parsed.push_back({static_cast<int>(values[i]), values[i + 1], values[i + 2], values[i + 3], values[i + 4]});
  }
  std::lock_guard<std::mutex> lock(g_session.hitMutex);
  g_session.hitRegions = std::move(parsed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_edde746_plezy_xr_ImmersiveSession_nativeSetStereoMode(JNIEnv*, jclass, jint mode) {
  const int layout = mode >= 0 && mode < kStereoLayoutCount ? mode : 0;
  g_session.stereoMode.store(layout);
  LOGI("stereo mode set to %d", layout);
}

extern "C" JNIEXPORT void JNICALL
Java_com_edde746_plezy_xr_ImmersiveSession_nativeSetContentShape(JNIEnv*, jclass, jfloat aspect,
                                                                 jboolean letterboxed) {
  g_session.contentLetterboxed.store(letterboxed == JNI_TRUE);
  g_session.contentAspect.store(static_cast<float>(aspect));
  LOGI("content shape %.3f:1 %s", static_cast<double>(aspect), letterboxed ? "letterboxed" : "full-frame");
}

extern "C" JNIEXPORT void JNICALL
Java_com_edde746_plezy_xr_ImmersiveSession_nativeSetOsdVisible(JNIEnv*, jclass, jboolean visible) {
  g_session.osdVisible.store(visible == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL Java_com_edde746_plezy_xr_ImmersiveSession_nativeStop(JNIEnv*, jclass) {
  Session& s = g_session;
  s.quit = true;
  if (s.thread.joinable()) s.thread.join();
}
