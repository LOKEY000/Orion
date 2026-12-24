package com.orion.emu.ingame

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Typeface
import android.os.Handler
import android.os.Looper
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import androidx.preference.PreferenceManager
import com.orion.emu.widget.RecordingSettings
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.min

/**
 * The recording's clock: a small pill with a blinking red dot and the time recorded. It can be dragged anywhere and is left where it was put; it
 * fades almost away when nobody touches it, so it hides little of the game. A tap opens three buttons: pause or go on, a screenshot, and stop.
 * It is an Android view, not drawn by the renderer, so it is never in the video.
 */
class RecordingBadge(context: Context, private val session: GameSession) : View(context) {

    private val density = resources.displayMetrics.density
    private val scaled = resources.displayMetrics.scaledDensity
    private val preferences = PreferenceManager.getDefaultSharedPreferences(context)
    private val main = Handler(Looper.getMainLooper())
    private val slop = ViewConfiguration.get(context).scaledTouchSlop

    private val back = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.BLACK; alpha = 150 }
    private val dot = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = 0xFFFF3B30.toInt() }
    private val ink = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textSize = 11f * scaled
        typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
    }
    private val line = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        style = Paint.Style.STROKE
        strokeWidth = 1.6f * density
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
    }
    private val solid = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.WHITE }
    private val box = RectF()
    private val path = Path()

    private var expanded = false
    private var blink = true
    private var ticks = 0
    private var shown = ""
    private var moved = false
    private var downX = 0f
    private var downY = 0f
    private var startX = 0f
    private var startY = 0f
    private var placed = false

    /** True while the game is in a small window: nothing is shown then. */
    var suppressed = false
        set(value) {
            field = value
            refresh()
        }

    private fun dp(value: Float) = value * density
    private val pillHeight get() = dp(24f)
    private val pad get() = dp(8f)
    private val button get() = dp(28f)

    private val tick = object : Runnable {
        override fun run() {
            if (visibility != VISIBLE) return
            ticks++
            if (ticks % 2 == 0) blink = !blink                      // the dot: on for half a second, then dim
            val now = clock(session.recordingElapsedMs)
            if (now.length != shown.length) requestLayout()
            shown = now
            invalidate()
            main.postDelayed(this, 250)
        }
    }

    private val fade = Runnable { animate().alpha(REST).setDuration(700).start() }
    private val fold = Runnable {
        if (expanded) {
            expanded = false
            requestLayout()
            invalidate()
        }
    }

    init {
        alpha = REST
        visibility = GONE
        contentDescription = "Recording time"
    }

    /** Shows or hides the badge to match the recording; call on the UI thread when it starts, stops, pauses or goes on. */
    fun refresh() {
        val show = !suppressed && session.recording && preferences.getBoolean(RecordingSettings.BADGE, true)
        main.removeCallbacks(tick)
        if (show) {
            if (visibility != VISIBLE) {
                expanded = false
                shown = clock(session.recordingElapsedMs)
                visibility = VISIBLE
                wake()
            }
            blink = true
            main.post(tick)
        } else {
            visibility = GONE
            expanded = false
        }
        invalidate()
    }

    private fun clock(milliseconds: Long): String {
        val seconds = (milliseconds / 1000).toInt()
        val hours = seconds / 3600
        return if (hours > 0) String.format("%d:%02d:%02d", hours, seconds / 60 % 60, seconds % 60) else String.format("%02d:%02d", seconds / 60, seconds % 60)
    }

    /** Fully visible for a moment after a touch, then nearly clear again; the buttons fold away a little later. */
    private fun wake() {
        main.removeCallbacks(fade)
        main.removeCallbacks(fold)
        animate().cancel()
        animate().alpha(1f).setDuration(120).start()
        main.postDelayed(fade, 2500)
        main.postDelayed(fold, 5000)
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val clockWidth = ink.measureText(if (shown.length > 5) "0:00:00" else "00:00")
        val buttons = if (expanded) 3 * button else 0f
        setMeasuredDimension((pad + dp(7f) + dp(6f) + clockWidth + pad + buttons).toInt(), pillHeight.toInt())
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        if (!placed) place() else keepInside()
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        post { if (!placed) place() }
    }

    override fun onDetachedFromWindow() {
        main.removeCallbacksAndMessages(null)
        super.onDetachedFromWindow()
    }

    /** Where it was left last, or the top left corner. */
    private fun place() {
        val parent = parent as? View ?: return
        if (parent.width == 0 || width == 0) return
        placed = true
        val savedX = preferences.getFloat(KEY_X, Float.NaN)
        val savedY = preferences.getFloat(KEY_Y, Float.NaN)
        x = if (savedX.isNaN()) dp(8f) else savedX
        y = if (savedY.isNaN()) dp(8f) else savedY
        keepInside()
    }

    private fun keepInside() {
        val parent = parent as? View ?: return
        x = min(max(0f, x), max(0f, (parent.width - width).toFloat()))
        y = min(max(0f, y), max(0f, (parent.height - height).toFloat()))
    }

    override fun onDraw(canvas: Canvas) {
        val h = pillHeight
        box.set(0f, 0f, width.toFloat(), h)
        canvas.drawRoundRect(box, h / 2, h / 2, back)

        // the dot blinks while recording; paused, it stays on, dim
        val paused = session.recordingPaused
        dot.alpha = if (paused) 90 else if (blink) 255 else 70
        val cy = h / 2
        canvas.drawCircle(pad + dp(3.5f), cy, dp(3f), dot)
        val baseline = cy - (ink.ascent() + ink.descent()) / 2
        canvas.drawText(shown, pad + dp(7f) + dp(6f), baseline, ink)

        if (!expanded) return
        val left = width - 3 * button
        for (i in 0 until 3) {
            val mid = left + (i + 0.5f) * button
            when (i) {
                0 -> if (paused) {                                           // play
                    path.reset()
                    path.moveTo(mid - dp(3.5f), cy - dp(5f))
                    path.lineTo(mid + dp(5f), cy)
                    path.lineTo(mid - dp(3.5f), cy + dp(5f))
                    path.close()
                    canvas.drawPath(path, solid)
                } else {                                                     // pause
                    canvas.drawRoundRect(mid - dp(4.5f), cy - dp(5f), mid - dp(1.5f), cy + dp(5f), dp(1f), dp(1f), solid)
                    canvas.drawRoundRect(mid + dp(1.5f), cy - dp(5f), mid + dp(4.5f), cy + dp(5f), dp(1f), dp(1f), solid)
                }
                1 -> {                                                       // camera
                    box.set(mid - dp(6.5f), cy - dp(4f), mid + dp(6.5f), cy + dp(5.5f))
                    canvas.drawRoundRect(box, dp(2f), dp(2f), line)
                    canvas.drawCircle(mid, cy + dp(0.8f), dp(2.4f), line)
                    canvas.drawLine(mid - dp(2.5f), cy - dp(5.5f), mid + dp(2.5f), cy - dp(5.5f), line)
                }
                else -> canvas.drawRoundRect(mid - dp(4.5f), cy - dp(4.5f), mid + dp(4.5f), cy + dp(4.5f), dp(1.5f), dp(1.5f), solid)   // stop
            }
        }
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                downX = event.rawX
                downY = event.rawY
                startX = x
                startY = y
                moved = false
                wake()
            }
            MotionEvent.ACTION_MOVE -> {
                val dx = event.rawX - downX
                val dy = event.rawY - downY
                if (!moved && (abs(dx) > slop || abs(dy) > slop)) moved = true
                if (moved) {
                    x = startX + dx
                    y = startY + dy
                    keepInside()
                }
            }
            MotionEvent.ACTION_UP -> {
                if (moved) preferences.edit().putFloat(KEY_X, x).putFloat(KEY_Y, y).apply() else tap(event.x)
                wake()
            }
        }
        return true
    }

    private fun tap(at: Float) {
        if (!expanded) {
            expanded = true
            requestLayout()
            invalidate()
            return
        }
        val first = width - 3 * button
        if (at < first) {
            expanded = false
            requestLayout()
            invalidate()
            return
        }
        when (((at - first) / button).toInt()) {
            0 -> session.toggleRecordingPause()
            1 -> session.takeScreenshot()
            else -> session.toggleRecording()           // ends the recording
        }
        invalidate()
    }

    private companion object {
        const val REST = 0.35f
        const val KEY_X = "rec_badge_x"
        const val KEY_Y = "rec_badge_y"
    }
}
