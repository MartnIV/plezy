package com.edde746.plezy.xr

import android.app.Activity
import android.app.ActivityManager
import android.content.Intent
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.Surface
import com.edde746.plezy.MainActivity
import com.edde746.plezy.mpv.ActiveVideoPlayer

/**
 * Owns the native OpenXR session and the Android Surface it composites.
 *
 * The Surface comes from xrCreateSwapchainAndroidSurfaceKHR, so anything that
 * can write to a Surface can be the picture in the headset: a Canvas while this
 * is being brought up, and mpv once it is wired to the player. The application
 * never touches the swapchain images itself.
 */
object ImmersiveSession {
  private const val TAG = "PlezyXR"

  /**
   * Layer resolution. Independent of the headset's panel: it is the size of the
   * picture the compositor samples, so it should follow the video rather than
   * the display.
   */
  const val DEFAULT_WIDTH = 1920
  const val DEFAULT_HEIGHT = 1080

  @JvmStatic
  external fun nativeStart(activity: Activity, width: Int, height: Int): Surface?

  @JvmStatic
  external fun nativeStop()

  @JvmStatic
  external fun nativeOsdSurface(): Surface?

  @JvmStatic
  external fun nativeSetOsdVisible(visible: Boolean)

  @JvmStatic
  external fun nativeSetContentFps(fps: Float)

  /** Where the bar's controls are, for the laser. See ImmersiveOsd.hitRegions. */
  @JvmStatic
  external fun nativeSetOsdHitRegions(regions: FloatArray)

  /** 0 2D, 1 SBS, 2 TB, 3 SBS with the eyes swapped, 4 TB swapped. Mirrors StereoLayout in the session. */
  @JvmStatic
  external fun nativeSetStereoMode(mode: Int)

  /** The film's display aspect, and whether the renderer letterboxed it into the swapchain. */
  @JvmStatic
  external fun nativeSetContentShape(aspect: Float, letterboxed: Boolean)

  @JvmStatic
  external fun nativeStarfieldSurface(): Surface?

  @JvmStatic
  external fun nativeSubtitleSurface(): Surface?

  /**
   * Tells the session what frame rate the film runs at, so the headset can be
   * asked for a whole multiple of it.
   *
   * Safe before the session exists: the value is held and applied once the
   * frame loop is running, which is the common case -- playback usually starts
   * on the panel and moves to the headset afterwards.
   */
  fun setContentFps(fps: Double) {
    if (!loaded || fps <= 0.0) return
    nativeSetContentFps(fps.toFloat())
  }

  // The 3D layout for the film that is loaded, and the key it is remembered
  // under. Held here rather than only in the session because the hint usually
  // arrives while the film is still on the panel, before the library is even
  // loaded.
  private const val STEREO_PREFS = "immersive_stereo_layout"
  private const val STEREO_LAYOUTS = 5

  @Volatile
  private var stereoKey: String? = null

  @Volatile
  private var stereoMode = 0

  /**
   * Sets the 3D layout for a newly loaded film: the one the viewer chose for it
   * last time if there is one, otherwise what its name declares.
   *
   * A remembered choice beats the name on purpose. The name is a guess that is
   * right nearly always; when it is wrong the viewer fixes it once, with the
   * grip, and should never have to fix it again -- swapped eyes above all,
   * which no name says.
   */
  fun setStereoHint(context: android.content.Context, key: String, detected: Int) {
    val remembered = context.getSharedPreferences(STEREO_PREFS, android.content.Context.MODE_PRIVATE).getInt(key, -1)
    val mode = if (remembered in 0 until STEREO_LAYOUTS) remembered else detected.coerceIn(0, 2)
    Log.i(TAG, "3D layout for $key: $mode (${if (remembered >= 0) "remembered" else "from the name"})")
    stereoKey = key
    stereoMode = mode
    if (loaded) nativeSetStereoMode(mode)
  }

  private fun rememberStereoMode(mode: Int) {
    stereoMode = mode
    val key = stereoKey ?: return
    appContext?.getSharedPreferences(STEREO_PREFS, android.content.Context.MODE_PRIVATE)
      ?.edit()?.putInt(key, mode)?.apply()
  }

  /**
   * Tells the session the film's shape so the screen takes it, instead of the
   * picture being stretched over a fixed 16:9 frame. Held like the frame rate,
   * so it can arrive before the session exists.
   */
  fun setContentShape(displayWidth: Int, displayHeight: Int, letterboxed: Boolean) {
    if (!loaded || displayWidth <= 0 || displayHeight <= 0) return
    nativeSetContentShape(displayWidth.toFloat() / displayHeight.toFloat(), letterboxed)
  }

  /**
   * Shows the control bar and starts the countdown to hiding it again.
   *
   * Auto-hiding matters more here than on a screen: the bar floats in the
   * room, so leaving it up puts a permanent object in the viewer's field of
   * view for a two-hour film.
   */
  private val osdHandler = Handler(Looper.getMainLooper())
  private var osdHideRunnable: Runnable? = null
  /**
   * How long the bar stays up after the last press.
   *
   * Longer than a screen OSD would need: this is the only way to control
   * anything now, and it floats in the room, so it has to linger long enough
   * to be used but not so long that it becomes furniture during a film.
   */
  private const val OSD_VISIBLE_MS = 5_000L

  /** How long the preview survives the last skip before the real position wins. */
  private const val PREVIEW_HOLD_MS = 900L

  @Volatile
  private var lastStatus: ImmersivePlaybackStatus? = null

  @Volatile
  private var starfieldDrawn = false

  /**
   * Where a held seek has reached, shown on the bar before the player gets
   * there.
   *
   * A real seek only reports its new position once it completes, and a held
   * skip issues them faster than that, so the bar sat still while the viewer
   * travelled -- holding a control and seeing nothing move is seeking blind.
   * This advances by the configured step for every skip issued and is handed
   * back to the real position once the player catches up.
   */
  @Volatile
  private var previewPositionMs: Long? = null
  private var previewClear: Runnable? = null

  @Synchronized
  fun showOsd(status: ImmersivePlaybackStatus, autoHide: Boolean = true) {
    lastStatus = status
    val surface = nativeOsdSurface()
    if (surface == null) {
      Log.w(TAG, "no OSD surface; the control bar cannot be drawn")
      return
    }
    ImmersiveOsd.draw(surface, withPreview(status), buttons = barIcons, focusedButton = focusedButton,
      seeking = previewPositionMs != null)
    nativeSetOsdHitRegions(ImmersiveOsd.hitRegions)
    nativeSetOsdVisible(true)
    Log.i(TAG, "osd shown: ${status.positionMs}/${status.durationMs} playing=${status.isPlaying} focus=$focusedButton")
    osdHideRunnable?.let(osdHandler::removeCallbacks)
    if (!autoHide) return
    val hide = Runnable { nativeSetOsdVisible(false) }
    osdHideRunnable = hide
    osdHandler.postDelayed(hide, OSD_VISIBLE_MS)
  }

  /**
   * Shows the bar with a one-off message in place of the title.
   *
   * Falls back to a blank status when nothing is playing, so the 3D layout can
   * still be cycled and seen while the bring-up pattern is up.
   */
  @Synchronized
  fun showNotice(text: String) {
    val status = lastStatus ?: ImmersivePlaybackStatus(false, 0, 0, "")
    val surface = nativeOsdSurface() ?: return
    ImmersiveOsd.draw(surface, withPreview(status), notice = text.ifEmpty { null }, buttons = barIcons,
      focusedButton = focusedButton, seeking = previewPositionMs != null)
    nativeSetOsdHitRegions(ImmersiveOsd.hitRegions)
    nativeSetOsdVisible(true)
    osdHideRunnable?.let(osdHandler::removeCallbacks)
    val hide = Runnable { nativeSetOsdVisible(false) }
    osdHideRunnable = hide
    osdHandler.postDelayed(hide, OSD_VISIBLE_MS)
    Log.i(TAG, "osd notice: $text")
  }

  /**
   * Drops the preview a moment after the last skip.
   *
   * Not on the next position report: those arrive throughout a held seek and
   * are always behind it, so clearing on one would snap the bar backwards
   * mid-hold. Waiting until the skips stop lets the player catch up first.
   */
  private fun armPreviewExpiry() {
    previewClear?.let(osdHandler::removeCallbacks)
    val clear = Runnable {
      previewPositionMs = null
      lastStatus?.let { updateOsd(it) }
    }
    previewClear = clear
    osdHandler.postDelayed(clear, PREVIEW_HOLD_MS)
  }

  /** Applies the preview, when one is running, to what the bar draws. */
  private fun withPreview(status: ImmersivePlaybackStatus): ImmersivePlaybackStatus {
    val preview = previewPositionMs ?: return status
    return status.copy(positionMs = preview)
  }

  /** Redraws without disturbing the hide countdown, for ticking the clock. */
  @Synchronized
  fun updateOsd(status: ImmersivePlaybackStatus) {
    lastStatus = status
    val surface = nativeOsdSurface() ?: return
    ImmersiveOsd.draw(surface, withPreview(status), buttons = barIcons, focusedButton = focusedButton,
      seeking = previewPositionMs != null)
    nativeSetOsdHitRegions(ImmersiveOsd.hitRegions)
  }

  @Synchronized
  fun hideOsd() {
    osdHideRunnable?.let(osdHandler::removeCallbacks)
    osdHideRunnable = null
    nativeSetOsdVisible(false)
  }

  private var loaded = false

  /** Application context, kept so the background can be read from assets. */
  @Volatile
  private var appContext: android.content.Context? = null

  /**
   * Notified when the runtime ends the session -- the Meta button, the headset
   * coming off, the system menu. The activity has to finish itself then:
   * otherwise the frame loop stops while the activity stays up showing
   * nothing, and the only way out is force-killing the app.
   */
  @Volatile
  var onSessionEnded: (() -> Unit)? = null

  /** Called from the session thread in immersive_session.cpp. */
  @JvmStatic
  fun onSessionEndedFromNative() {
    onSessionEnded?.invoke()
  }

  // Mirrors the action codes in immersive_session.cpp.
  const val INPUT_PLAY_PAUSE = 1
  const val INPUT_SEEK_BACKWARD = 2
  const val INPUT_SEEK_FORWARD = 3
  const val INPUT_EXIT = 4

  /**
   * Controller input, called from the session thread.
   *
   * Playback actions go to Dart rather than straight to the player core: Dart
   * owns the playback state, the progress reporting and the panel's own
   * controls, and driving the core directly behind its back would leave all
   * three disagreeing about whether the film is playing.
   */
  // Mirrors kInputStereoModeBase in immersive_session.cpp: the mode rides in
  // the action code so the bridge needs no second callback, and therefore no
  // second R8 keep rule to be forgotten later.
  private const val INPUT_STEREO_MODE_BASE = 10
  private const val INPUT_FOCUS_BASE = 20
  private const val INPUT_BACKGROUND_BASE = 30
  private const val INPUT_SCREEN_BASE = 40
  private const val INPUT_TILT_BASE = 50
  // Mirrors the pointer codes in immersive_session.cpp.
  private const val INPUT_KEEP_ALIVE = 5
  private const val INPUT_SHOW_BAR = 6
  private const val INPUT_SCRUB_BASE = 100_000
  private const val INPUT_SEEK_TO_BASE = 200_000
  private const val INPUT_FRACTION_SCALE = 10_000

  @Volatile
  private var tiltFree = false

  private val screenLabels = arrayOf("Close", "Standard", "Cinema")

  @Volatile
  private var screenPreset = 1

  private val backgroundLabels = arrayOf("Black", "Space", "Passthrough")

  /** Which button the stick is on, and what the buttons say. */
  /**
   * Which control is lit. Never -1: every control lives in the bar now, so
   * there is no state in which nothing is focused and the bar looks inert.
   */
  @Volatile
  private var focusedButton = 1

  @Volatile
  private var backgroundMode = 0

  /**
   * Mirrors the button order in immersive_session.cpp.
   *
   * Play/pause is a button of its own as well as the bare A press, so the row
   * is a complete set of controls: reaching the bar should not mean losing the
   * one control the viewer wants most, or having to drop out of it to pause.
   * The label follows the state, so it always says what pressing it will do.
   */
  /**
   * The pills on the right. The three transport controls to their left are
   * drawn as glyphs and occupy focus 0, 1 and 2, so these start at 3.
   */
  /**
   * The bar's right-hand controls, as icons.
   *
   * They carried their current value as text until the labels grew and
   * collided with the clock; the value is announced in the bar's headline when
   * it changes instead, which is when it matters.
   */
  private val barIcons = listOf(BarIcon.SCREEN, BarIcon.TILT, BarIcon.BACKGROUND, BarIcon.EXIT)

  private val stereoLabels =
    arrayOf("2D", "3D side-by-side", "3D top/bottom", "3D side-by-side, eyes swapped", "3D top/bottom, eyes swapped")

  @JvmStatic
  fun onInputFromNative(action: Int) {
    if (action >= INPUT_SEEK_TO_BASE) {
      // Releasing a timeline drag: go where it was let go. The preview stays
      // until the player catches up, so the knob does not snap back first.
      val status = lastStatus ?: return
      val target = status.durationMs * (action - INPUT_SEEK_TO_BASE) / INPUT_FRACTION_SCALE
      previewPositionMs = target
      armPreviewExpiry()
      showOsd(status)
      val channel = MainActivity.immersiveInputChannel ?: return
      Handler(Looper.getMainLooper()).post {
        try {
          channel.invokeMethod("seekTo", mapOf("positionMs" to target))
        } catch (error: Throwable) {
          Log.w(TAG, "could not deliver immersive seek", error)
        }
      }
      return
    }
    if (action >= INPUT_SCRUB_BASE) {
      // Dragging the timeline: the bar follows the laser, nothing seeks yet.
      val status = lastStatus ?: return
      previewClear?.let(osdHandler::removeCallbacks)
      previewPositionMs = status.durationMs * (action - INPUT_SCRUB_BASE) / INPUT_FRACTION_SCALE
      showOsd(status)
      return
    }
    if (action == INPUT_KEEP_ALIVE || action == INPUT_SHOW_BAR) {
      val status = lastStatus
      if (status != null) showOsd(status) else showNotice("")
      return
    }
    if (action == INPUT_EXIT) {
      onSessionEnded?.invoke()
      return
    }
    if (action >= INPUT_TILT_BASE) {
      tiltFree = (action - INPUT_TILT_BASE) == 1
      showNotice(if (tiltFree) "Screen follows your view" else "Screen stays upright")
      return
    }
    if (action >= INPUT_SCREEN_BASE) {
      screenPreset = action - INPUT_SCREEN_BASE
      showNotice("Screen: ${screenLabels.getOrElse(screenPreset) { "?" }}")
      return
    }
    if (action >= INPUT_BACKGROUND_BASE) {
      backgroundMode = action - INPUT_BACKGROUND_BASE
      // Painted the first time it is asked for: most sessions never show it,
      // and three thousand stars is not work to do for nobody.
      if (backgroundMode == 1 && !starfieldDrawn) {
        val sky = nativeStarfieldSurface()
        val context = appContext
        if (sky == null || context == null) {
          Log.w(TAG, "no starfield surface or context; the space background will be black")
        } else {
          ImmersiveOsd.drawStarfield(sky, context)
          starfieldDrawn = true
        }
      }
      showNotice("Background: ${backgroundLabels.getOrElse(backgroundMode) { "?" }}")
      return
    }
    if (action in (INPUT_FOCUS_BASE)..(INPUT_FOCUS_BASE + 8)) {
      focusedButton = action - INPUT_FOCUS_BASE
      Log.i(TAG, "focus -> $focusedButton")
      val status = lastStatus
      if (status != null) showOsd(status) else showNotice("")
      return
    }
    if (action >= INPUT_STEREO_MODE_BASE) {
      val mode = action - INPUT_STEREO_MODE_BASE
      rememberStereoMode(mode)
      stereoLabels.getOrNull(mode)?.let { showNotice(it) }
      return
    }
    val method = when (action) {
      INPUT_PLAY_PAUSE -> "playPause"
      INPUT_SEEK_BACKWARD -> "seekBackward"
      INPUT_SEEK_FORWARD -> "seekForward"
      else -> return
    }
    val status = lastStatus
    if (status != null && (action == INPUT_SEEK_FORWARD || action == INPUT_SEEK_BACKWARD)) {
      val from = previewPositionMs ?: status.positionMs
      val step = if (action == INPUT_SEEK_FORWARD) status.seekStepMs else -status.seekStepMs
      previewPositionMs = (from + step).coerceIn(0L, status.durationMs.coerceAtLeast(0L))
      armPreviewExpiry()
    }
    // Any press brings the bar back: pressing a button and seeing nothing
    // change is the worst outcome when there is no other feedback.
    status?.let { showOsd(it) }
    val channel = MainActivity.immersiveInputChannel ?: return
    Handler(Looper.getMainLooper()).post {
      try {
        channel.invokeMethod(method, null)
      } catch (error: Throwable) {
        Log.w(TAG, "could not deliver immersive input: $method", error)
      }
    }
  }

  @Synchronized
  fun start(activity: Activity, width: Int = DEFAULT_WIDTH, height: Int = DEFAULT_HEIGHT): Surface? {
    if (!loaded) {
      try {
        System.loadLibrary("plezy_xr")
        loaded = true
      } catch (error: UnsatisfiedLinkError) {
        Log.e(TAG, "libplezy_xr.so failed to load", error)
        return null
      }
    }
    // Every session builds new swapchains, so anything painted into the last
    // one is gone: the flag must not survive the session that set it, or the
    // sky is drawn once ever and is black on every subsequent visit.
    starfieldDrawn = false
    focusedButton = 1
    appContext = activity.applicationContext
    val surface = nativeStart(activity, width, height)
    if (surface != null) nativeSetStereoMode(stereoMode)
    return surface
  }

  @Synchronized
  fun stop() {
    if (loaded) nativeStop()
  }
}

/**
 * Shows playback on the immersive screen.
 *
 * The player itself is not moved: [ActiveVideoPlayer] hands back the same core
 * the panel was driving and it is pointed at this session's swapchain, so
 * decoding, tracks and position carry across untouched. The panel activity
 * stays alive but backgrounded -- finishing it, as Meta's hybrid-app guidance
 * suggests, would take the FlutterEngine and the player down with it.
 *
 * With no player running it falls back to the bring-up test pattern, which also
 * keeps this launchable on its own:
 *   adb shell am force-stop com.edde746.plezy
 *   adb shell am start -n com.edde746.plezy/.xr.ImmersivePlayerActivity
 */
class ImmersivePlayerActivity : Activity() {
  private var surface: Surface? = null
  private var attachedToPlayer = false
  private val returnHandler = Handler(Looper.getMainLooper())
  private var pendingReturn: Runnable? = null

  override fun onCreate(savedInstanceState: Bundle?) {
    super.onCreate(savedInstanceState)
    val started = ImmersiveSession.start(this)
    if (started == null) {
      Log.e(TAG, "immersive session did not start; leaving")
      finish()
      return
    }
    surface = started
    ImmersiveSession.onSessionEnded = { runOnUiThread { returnToPanel() } }

    val core = ActiveVideoPlayer.current()
    if (core != null) {
      // The subtitle plane goes with the picture: mpv renders subtitles into
      // it, and its layer is composited with the same geometry as the film.
      val subtitles = ImmersiveSession.nativeSubtitleSurface()
      // Before the attach, which publishes the current shape straight away.
      core.externalVideoShapeListener = ImmersiveSession::setContentShape
      core.attachExternalVideoSurface(
        started,
        subtitles,
        ImmersiveSession.DEFAULT_WIDTH,
        ImmersiveSession.DEFAULT_HEIGHT,
      )
      attachedToPlayer = true
      Log.i(TAG, "video output redirected to the immersive swapchain")
    } else {
      Log.i(TAG, "no active player; showing the bring-up pattern")
      paintTestPattern(started)
    }
  }

  /**
   * Deliberately asymmetric: bright corner blocks and an off-centre bar make it
   * obvious if the layer is mirrored, rotated, letterboxed or cropped, which a
   * plain colour fill or a centred logo would hide.
   */
  private fun paintTestPattern(target: Surface) {
    val canvas: Canvas = try {
      target.lockCanvas(null)
    } catch (error: Throwable) {
      Log.e(TAG, "could not lock the swapchain surface for drawing", error)
      return
    }
    try {
      val w = canvas.width.toFloat()
      val h = canvas.height.toFloat()
      canvas.drawColor(Color.rgb(16, 16, 24))

      val paint = Paint().apply { isAntiAlias = true }
      paint.color = Color.rgb(220, 60, 60)
      canvas.drawRect(0f, 0f, w * 0.12f, h * 0.2f, paint)          // top-left
      paint.color = Color.rgb(60, 200, 90)
      canvas.drawRect(w * 0.88f, 0f, w, h * 0.2f, paint)           // top-right
      paint.color = Color.rgb(70, 120, 240)
      canvas.drawRect(0f, h * 0.8f, w * 0.12f, h, paint)           // bottom-left
      paint.color = Color.rgb(230, 200, 60)
      canvas.drawRect(w * 0.7f, h * 0.45f, w * 0.95f, h * 0.55f, paint)  // off-centre bar

      paint.color = Color.WHITE
      paint.textSize = h * 0.09f
      paint.textAlign = Paint.Align.CENTER
      canvas.drawText("PLEZY VR", w / 2f, h * 0.35f, paint)
      paint.textSize = h * 0.05f
      canvas.drawText("${canvas.width} x ${canvas.height}", w / 2f, h * 0.68f, paint)
    } finally {
      target.unlockCanvasAndPost(canvas)
    }
    Log.i(TAG, "test pattern posted to the swapchain surface")
  }

  /**
   * Gives the viewer back to the 2D panel.
   *
   * The panel was never finished -- it owns the FlutterEngine and the player --
   * so it is still sitting in its own task and only needs raising. Starting it
   * by intent instead launches a *second* copy: the panel declares an empty
   * taskAffinity, so FLAG_ACTIVITY_NEW_TASK makes another task rather than
   * finding the existing one, and the viewer comes back to two Plezy panels,
   * one showing the library and one still holding the film.
   *
   * moveTaskToFront raises the original. The app already holds REORDER_TASKS
   * for its own task switching.
   */
  private fun returnToPanel() {
    if (isFinishing || isDestroyed) return
    val panelTaskId = intent?.getIntExtra(EXTRA_PANEL_TASK_ID, -1) ?: -1
    if (panelTaskId >= 0) {
      try {
        val activityManager = getSystemService(ACTIVITY_SERVICE) as ActivityManager
        activityManager.moveTaskToFront(panelTaskId, 0)
      } catch (error: Throwable) {
        Log.w(TAG, "could not raise the panel task", error)
      }
    }
    // Finishing removes this task, so the shell stops showing an immersive
    // panel next to the one being returned to.
    finishAndRemoveTask()
  }

  /**
   * Being stopped is not leaving, and no timeout can tell the two apart.
   *
   * Horizon OS stops this activity for its own interruptions, the
   * roomscale/stationary boundary prompt above all -- which appears the moment
   * an app goes immersive, and stays up until a human reads and answers it.
   * A grace period long enough for that is long enough to be useless as a
   * departure signal, so leaving is driven by the viewer instead: B, Y, or the
   * button on the bar. The runtime's own EXITING state still ends the session.
   *
   * What remains here is caretaking, not a way out: an activity left stopped
   * for a long stretch is one nobody came back to, and holding an OpenXR
   * session and a redirected video surface open for it serves no one.
   */
  override fun onStop() {
    super.onStop()
    if (isFinishing) return
    val pending = Runnable { if (!isFinishing && !isDestroyed) returnToPanel() }
    pendingReturn = pending
    returnHandler.postDelayed(pending, ABANDONED_SESSION_MS)
  }

  override fun onStart() {
    super.onStart()
    pendingReturn?.let(returnHandler::removeCallbacks)
    pendingReturn = null
  }

  override fun onDestroy() {
    super.onDestroy()
    pendingReturn?.let(returnHandler::removeCallbacks)
    pendingReturn = null
    ImmersiveSession.onSessionEnded = null
    // Order matters: the player has to let go of the swapchain surface before
    // the session tears it down, or mpv keeps writing into freed buffers.
    if (attachedToPlayer) {
      ActiveVideoPlayer.current()?.externalVideoShapeListener = null
      ActiveVideoPlayer.current()?.detachExternalVideoSurface()
      attachedToPlayer = false
    }
    surface = null
    ImmersiveSession.stop()
  }

  companion object {
    private const val TAG = "PlezyXR"

    /** The panel's task id, so leaving can raise it rather than clone it. */
    const val EXTRA_PANEL_TASK_ID = "plezy.panel_task_id"

    /**
     * How long a stopped activity may sit before it is treated as abandoned.
     *
     * Deliberately generous: this is cleanup for a session nobody returned to,
     * not the route back to the panel. Anything short enough to feel like a
     * way out also fires while the viewer is answering a system prompt.
     */
    private const val ABANDONED_SESSION_MS = 120_000L
  }
}
