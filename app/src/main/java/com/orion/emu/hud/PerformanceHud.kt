package com.orion.emu.hud

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Typeface
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.view.View
import android.view.WindowInsets
import com.orion.emu.widget.GlassPainter
import java.text.DateFormat
import java.util.Date
import java.util.Locale
import kotlin.math.ceil

/**
 * The performance display over a running game, drawn on one canvas twice a second. It never takes touches.
 *
 * It holds still while the numbers change: a moving number keeps the room of the widest it has been lately, and a thing
 * the phone can tell stays in its place, with a dash while there is nothing to say.
 */
class PerformanceHud(context: Context) : View(context) {

    enum class Style(val label: String) { OFF("Off"), FPS("FPS"), BAR("Bar"), PANEL("Panel") }

    enum class Corner(val mark: String) {
        TOP_LEFT("↖"), TOP("↑"), TOP_RIGHT("↗"), BOTTOM_LEFT("↙"), BOTTOM("↓"), BOTTOM_RIGHT("↘")
    }

    val frames = FrameStats()

    /** Told where the display lies on the view, and with null when it is not shown. */
    var covers: ((RectF?) -> Unit)? = null
    private val covered = RectF()

    /** What Orion put into the container, and the GPU's name and the screen's size, for the items that show them. */
    var layers: GraphicsInUse.Layers? = null
    var gpu = ""
    var resolution = ""
    /** Asks the renderer what drew the last frame; see XServerView.nativeFilterState. */
    var scaling: (() -> Int)? = null
    /** Asks frame generation what it is doing: {state, frames shown per game frame, the game's frame rate, the frame rate shown, GPU ms per generated frame}. */
    var frameGen: (() -> FloatArray)? = null

    var style = Style.OFF
        set(value) {
            if (field != value) widths.clear()
            field = value
            visibility = if (value == Style.OFF) GONE else VISIBLE
            if (value == Style.OFF) tell(null)
            schedule()
        }
    var corner = Corner.TOP_LEFT
        set(value) {
            field = value
            invalidate()
        }

    /** 0 to 1: how solid the glass behind the numbers is. */
    var backing = 0.4f
        set(value) {
            field = value.coerceIn(0f, 1f)
            invalidate()
        }
    var scale = 1f
        set(value) {
            val next = value.coerceIn(HudSettings.SMALLEST, HudSettings.LARGEST)
            if (field != next) widths.clear()
            field = next
            invalidate()
        }
    var items: Set<HudItem> = HudSettings.items("")
        set(value) {
            if (field != value) widths.clear()
            field = value
            invalidate()
        }

    /** The room a moving number has, and when it last needed all of it. */
    private class Room(var width: Float, var needed: Long)

    /** The room of each moving number since the look was last changed. */
    private val widths = HashMap<String, Room>()

    private var phone: DeviceReadings.Reading? = null
    /** Whether the phone has been asked once; until then the bar and the panel wait, so as not to grow at once. */
    private var heard = false
    private var api: GraphicsInUse.Api? = null
    private var reading: FrameStats.Reading? = null
    /** What frame generation is doing, while it is making frames: {state, multiplier, the game's frame rate, the frame rate shown, GPU ms}. */
    private var generating: FloatArray? = null

    // the phone's own numbers are read on a thread of their own: the GPU clock needs a short wait between two reads
    private var sampler: Handler? = null

    private val density = resources.displayMetrics.density
    private val edge = Paint(Paint.ANTI_ALIAS_FLAG)
    private val line = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        this.style = Paint.Style.STROKE
        strokeJoin = Paint.Join.ROUND
        strokeCap = Paint.Cap.ROUND
    }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { fontFeatureSettings = "tnum" }
    // Inter, the face of the on-screen controls
    private val bold = inter(700)
    private val plain = inter(500)
    private val path = Path()
    private val box = RectF()

    private var glass: Bitmap? = null
    private var glassKey = ""

    private val tick = object : Runnable {
        override fun run() {
            refresh()
            if (style != Style.OFF && isAttachedToWindow) postDelayed(this, INTERVAL)
        }
    }

    init {
        visibility = GONE
    }

    private fun schedule() {
        removeCallbacks(tick)
        val shown = style != Style.OFF && isAttachedToWindow
        if (shown) post(tick)
        // the frame rate alone needs nothing from the phone
        if (shown && style != Style.FPS) startSampling() else stopSampling()
    }

    private fun startSampling() {
        if (sampler != null) return
        val thread = HandlerThread("OrionHud", android.os.Process.THREAD_PRIORITY_BACKGROUND).apply { start() }
        val handler = Handler(thread.looper)
        sampler = handler
        handler.post(object : Runnable {
            val device = DeviceReadings(context.applicationContext)
            val graphics = GraphicsInUse()
            var slices = 0
            override fun run() {
                if (sampler !== handler) {
                    device.close()
                    thread.quitSafely()
                    return
                }
                if (slices % SLICES == 0) {
                    val result = runCatching { device.read() }.getOrNull()
                    post {
                        if (sampler !== handler) return@post
                        if (result != null) phone = result
                        if (!heard) {
                            heard = true
                            invalidate()
                        }
                    }
                    val wanted = layers
                    if (wanted != null && slices % (SLICES * 3) == 0) {
                        // nothing found says nothing new: Wine does not stop using what it used a moment ago
                        val found = runCatching { graphics.read(wanted) }.getOrNull()
                        if (found != null) post { if (sampler === handler) api = found }
                    }
                } else device.slice()
                slices++
                handler.postDelayed(this, SLICE_INTERVAL)
            }
        })
    }

    private fun stopSampling() {
        sampler = null
        phone = null
        heard = false
        api = null
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        schedule()
    }

    override fun onDetachedFromWindow() {
        removeCallbacks(tick)
        stopSampling()
        super.onDetachedFromWindow()
    }

    private fun refresh() {
        reading = frames.read(System.nanoTime())
        generating = frameGen?.invoke()?.takeIf { it.size >= 5 && it[0].toInt() == 2 }
        invalidate()
    }

    /** A part of a reading, and for a moving number the [usual] form of it, whose room it has from the start. */
    private class Cell(val value: String, val usual: String = "")

    /**
     * One reading, written as its cells with a dot between them. [key] says which thing it is. Numbers that move all the
     * time are [live] and keep their room; words that change only now and then take just what they need, so that no
     * metric stands further from the next than another.
     */
    private class Entry(val key: String, val label: String, val cells: List<Cell>, val color: Int, val live: Boolean = false) {
        constructor(key: String, label: String, value: String, color: Int) : this(key, label, listOf(Cell(value)), color)

        val value get() = cells.joinToString(DOT) { it.value }
    }

    private fun shown(item: HudItem) = item in items

    private fun entries(full: Boolean): List<Entry> {
        val list = ArrayList<Entry>()
        if (shown(HudItem.API)) {
            val found = api
            if (found != null) list.add(Entry("api", found.name, found.by, AMBER))
            else layers?.let { list.add(Entry("api", "API", it.direct3d, AMBER)) }
        }
        if (shown(HudItem.UPSCALER)) scaling?.let { ask -> list.add(Entry("scale", "SCALE", scalingText(ask()), COOL)) }
        if (shown(HudItem.FRAMEGEN)) frameGen?.let { ask ->
            val v = ask()
            // the game's own frame rate, then the frame rate on the screen with the generated frames in it, and how many frames come of each game frame
            when (v[0].toInt()) {
                2 -> list.add(Entry("fg", "FG", listOf(Cell(String.format(Locale.US, "%.1f×", v[1]), "0.0×"), Cell(String.format(Locale.US, "%.1f ms", v[4]), "00.0 ms")), AMBER, live = true))
                1 -> if (v[2] > 0) list.add(Entry("fg", "FG", String.format(Locale.US, "idle · %.0f", v[2]), SOFT))
                3 -> list.add(Entry("fg", "FG", "unavailable", SOFT))
                4 -> list.add(Entry("fg", "FG", "paused · heavy", SOFT))
            }
        }
        val p = phone
        if (p != null) {
            val graphics = ArrayList<Cell>()
            if (shown(HudItem.GPU) && p.gpuReadable) graphics.add(Cell("${p.gpuLoad ?: "–"}%", "00%"))
            if (shown(HudItem.GPU_CLOCK) && p.gpuClockReadable) {
                val most = if (full) p.gpuMaxMhz?.let { " / $it" }.orEmpty() else ""
                graphics.add(Cell("${p.gpuMhz ?: "–"}$most MHz", "000$most MHz"))
            }
            if (graphics.isNotEmpty()) list.add(Entry("gpu", "GPU", graphics, GPU, live = true))
            val cpu = ArrayList<Cell>()
            if (shown(HudItem.CPU)) cpu.add(Cell("${p.cpuLoad ?: "–"}%", "00%"))
            if (shown(HudItem.CPU_CLOCK)) p.cpuMhz?.let { cpu.add(Cell(String.format(Locale.US, "%.2f GHz", it / 1000f), "0.00 GHz")) }
            if (cpu.isNotEmpty()) list.add(Entry("cpu", "CPU", cpu, CPU, live = true))
            if (shown(HudItem.RAM)) {
                val most = if (full) String.format(Locale.US, " / %.1f", p.ramTotal / GIB) else ""
                val used = String.format(Locale.US, "%.1f", p.ramUsed / GIB)
                list.add(Entry("ram", "RAM", listOf(Cell("$used$most GB", "0.0$most GB")), RAM, live = true))
            }
            if (shown(HudItem.TEMP)) {
                // the processor's and the GPU's own sensors where the phone lets an app read them, the battery's always; the panel shows each, the bar the hottest
                val cells = ArrayList<Cell>()
                if (full) {
                    p.cpuCelsius?.let { cells.add(Cell("CPU $it°", "CPU 00°")) }
                    p.gpuCelsius?.let { cells.add(Cell("GPU $it°", "GPU 00°")) }
                    p.batteryCelsius?.let { cells.add(Cell(String.format(Locale.US, "%sBAT %.0f°", "", it), "BAT 00°")) }
                } else {
                    val hottest = listOfNotNull(p.cpuCelsius?.toFloat(), p.gpuCelsius?.toFloat(), p.batteryCelsius).maxOrNull()
                    hottest?.let { cells.add(Cell(String.format(Locale.US, "%.0f°C", it), "00°C")) }
                }
                if (cells.isNotEmpty()) list.add(Entry("temp", "TEMP", cells, heat(p.batteryCelsius ?: 0f, p.thermal), live = true))
            }
            // what the battery gives out cannot be read while it is being filled; say so rather than leave a gap
            if (shown(HudItem.POWER)) {
                val watts = p.watts
                if (watts != null) list.add(Entry("power", "PWR", listOf(Cell(String.format(Locale.US, "%.1f W", watts), "0.0 W")), POWER, live = true))
                else if (p.charging) list.add(Entry("power", "PWR", "charging", SOFT))
            }
            if (shown(HudItem.BATTERY)) p.batteryPercent?.let { list.add(Entry("battery", "BAT", if (p.charging) "$it% +" else "$it%", INK)) }
            // always in its place, so that the display does not grow just when the phone gets hot
            if (shown(HudItem.HEAT)) list.add(
                Entry("heat", "HEAT", if (p.thermal >= 3) "severe" else if (p.thermal >= 2) "high" else "ok", if (p.thermal >= 3) HOT else if (p.thermal >= 2) WARM else COOL),
            )
        }
        if (shown(HudItem.RESOLUTION) && resolution.isNotEmpty()) list.add(Entry("resolution", "RES", resolution, SOFT))
        if (shown(HudItem.GPU_NAME) && gpu.isNotEmpty()) list.add(Entry("name", "", gpu, SOFT))
        if (shown(HudItem.CLOCK)) list.add(Entry("clock", "", DateFormat.getTimeInstance(DateFormat.SHORT).format(Date()), SOFT))
        return list
    }

    private fun heat(celsius: Float, thermal: Int) = when {
        thermal >= 3 || celsius >= 45f -> HOT
        thermal >= 2 || celsius >= 41f -> WARM
        else -> COOL
    }

    private fun inter(weight: Int): Typeface =
        runCatching { Typeface.Builder(context.assets, "fonts/Inter.ttf").setFontVariationSettings("'wght' $weight").build() }
            .getOrNull() ?: Typeface.create("sans-serif-medium", if (weight >= 600) Typeface.BOLD else Typeface.NORMAL)

    private fun dp(value: Float) = value * density * scale

    override fun onDraw(canvas: Canvas) {
        when (style) {
            Style.OFF -> return
            Style.FPS -> pill(canvas)
            Style.BAR -> bar(canvas)
            Style.PANEL -> panel(canvas)
        }
    }

    /** The display as it looks now, for a recording: its picture on black, and where its top left corner lies on the view. */
    class Snapshot(val bitmap: android.graphics.Bitmap, val left: Int, val top: Int)

    /** Null when it is not shown. Call on the UI thread. */
    fun snapshot(): Snapshot? {
        if (style == Style.OFF || covered.isEmpty || width <= 0 || height <= 0) return null
        val left = kotlin.math.floor(covered.left).toInt().coerceAtLeast(0)
        val top = kotlin.math.floor(covered.top).toInt().coerceAtLeast(0)
        val right = kotlin.math.ceil(covered.right).toInt().coerceAtMost(width)
        val bottom = kotlin.math.ceil(covered.bottom).toInt().coerceAtMost(height)
        if (right <= left || bottom <= top) return null
        val bitmap = android.graphics.Bitmap.createBitmap(right - left, bottom - top, android.graphics.Bitmap.Config.ARGB_8888)
        val canvas = Canvas(bitmap)
        canvas.drawColor(0xFF000000.toInt())
        canvas.translate(-left.toFloat(), -top.toFloat())
        draw(canvas)
        return Snapshot(bitmap, left, top)
    }

    private fun insets() = if (android.os.Build.VERSION.SDK_INT >= 30) rootWindowInsets?.getInsets(WindowInsets.Type.displayCutout()) else null

    private fun place(width: Float, height: Float) {
        val insets = insets()
        val margin = 8f * density
        val x = when (corner) {
            Corner.TOP_LEFT, Corner.BOTTOM_LEFT -> margin + (insets?.left ?: 0)
            Corner.TOP, Corner.BOTTOM -> (this.width - width) / 2f
            else -> this.width - width - margin - (insets?.right ?: 0)
        }
        val top = corner == Corner.TOP_LEFT || corner == Corner.TOP || corner == Corner.TOP_RIGHT
        val y = if (top) margin + (insets?.top ?: 0) else this.height - height - margin - (insets?.bottom ?: 0)
        box.set(x, y, x + width, y + height)
        tell(box)
    }

    private fun tell(where: RectF?) {
        if (where == null) {
            if (covered.isEmpty) return
            covered.setEmpty()
        } else {
            if (covered == where) return
            covered.set(where)
        }
        val copy = where?.let(::RectF)
        // not from inside a draw: whoever listens may lay out views
        post { covers?.invoke(copy) }
    }

    /** The glass of the touch controls behind the numbers, drawn once for each size. */
    private fun pane(canvas: Canvas, radius: Float) {
        if (backing <= 0f) return
        val width = ceil(box.width()).toInt().coerceAtLeast(1)
        val height = ceil(box.height()).toInt().coerceAtLeast(1)
        val key = "$width $height $backing ${radius.toInt()}"
        if (key != glassKey || glass == null) {
            val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
            GlassPainter.panel(Canvas(bitmap), RectF(0f, 0f, width.toFloat(), height.toFloat()), radius, backing, density)
            glass = bitmap
            glassKey = key
        }
        canvas.drawBitmap(glass!!, box.left, box.top, edge)
    }

    /**
     * The room kept for a moving number, for the widest of [values]. It widens at once and narrows only when the wider
     * form has not come back for a while: a clock that touched four digits once is not followed by a hole for good.
     */
    private fun room(key: String, values: List<String>, size: Float, face: Typeface = plain): Float {
        var wanted = 0f
        for (value in values) wanted = maxOf(wanted, measure(value, size, face))
        val now = SystemClock.uptimeMillis()
        val room = widths.getOrPut(key) { Room(wanted, now) }
        if (wanted >= room.width || now - room.needed > KEPT_MS) {
            room.width = wanted
            room.needed = now
        }
        return room.width
    }

    private fun write(canvas: Canvas, value: String, x: Float, y: Float, size: Float, color: Int, face: Typeface = plain): Float {
        text.textSize = size
        text.typeface = face
        text.color = color
        // with little or no glass the shadow is what keeps the words readable over a bright scene
        text.setShadowLayer(dp(2.2f), 0f, dp(0.6f), 0xE6000000.toInt())
        canvas.drawText(value, x, y, text)
        return text.measureText(value)
    }

    private fun measure(value: String, size: Float, face: Typeface = plain): Float {
        text.textSize = size
        text.typeface = face
        return text.measureText(value)
    }

    /** The frame rate: the game's own, and while frames are being generated that, then the rate with them, "30 → 90". */
    private fun rate(): String {
        val fg = generating
        if (fg != null) return String.format(Locale.US, "%.0f → %.0f", fg[2], fg[3])
        return reading?.let { String.format(Locale.US, "%.0f", it.fps) } ?: "–"
    }
    private fun low() = reading?.let { String.format(Locale.US, "%.0f", it.low) } ?: "–"
    private fun frameTime() = reading?.times?.lastOrNull()?.let { String.format(Locale.US, "%.1f ms", it) } ?: "– ms"

    private fun rateWidth(size: Float) = room("rate$size", listOf("00", "000 → 000".takeIf { generating != null } ?: "00", rate()), size, bold)

    private fun pill(canvas: Canvas) {
        val number = rateWidth(dp(17f))
        val width = dp(22f) + number + dp(5f) + measure("FPS", dp(9f), bold)
        place(width, dp(28f))
        pane(canvas, box.height() / 2)
        val base = box.top + dp(20f)
        val x = box.left + dp(11f)
        // against its unit, so that a shorter number leaves its room before it
        write(canvas, rate(), x + number - measure(rate(), dp(17f), bold), base, dp(17f), AMBER, bold)
        write(canvas, "FPS", x + number + dp(5f), base, dp(9f), SOFT, bold)
    }

    private fun graph(canvas: Canvas, left: Float, top: Float, width: Float, height: Float) {
        val times = reading?.times ?: return
        if (times.size < 2) return
        // the scale holds 30 fps frames at half height and grows with slower ones
        var highest = 66.7f
        for (time in times) highest = maxOf(highest, time)
        path.rewind()
        for (i in times.indices) {
            val x = left + width * i / (times.size - 1)
            val y = top + height - height * (times[i] / highest)
            if (i == 0) path.moveTo(x, y) else path.lineTo(x, y)
        }
        line.color = AMBER
        line.strokeWidth = dp(1.2f)
        canvas.drawPath(path, line)
    }

    /** One part of the bar: its width, and how it draws itself with its left side at x on the line at base. */
    private class Part(val width: Float, val draw: (Canvas, Float, Float) -> Unit)

    private fun bar(canvas: Canvas) {
        if (!heard) return
        val parts = ArrayList<Part>()
        if (shown(HudItem.FPS)) {
            val number = rateWidth(dp(16f))
            parts.add(Part(number + dp(4f) + measure("FPS", dp(8.5f), bold)) { c, x, base ->
                write(c, rate(), x + number - measure(rate(), dp(16f), bold), base, dp(16f), AMBER, bold)
                write(c, "FPS", x + number + dp(4f), base, dp(8.5f), SOFT, bold)
            })
        }
        if (shown(HudItem.GRAPH)) parts.add(Part(dp(54f)) { c, x, base -> graph(c, x, base - dp(13f), dp(54f), dp(16f)) })
        val extra = ArrayList<Entry>()
        if (shown(HudItem.LOW)) extra.add(Entry("low", "1%", listOf(Cell(low(), "00")), SOFT, live = true))
        if (shown(HudItem.FRAMETIME)) extra.add(Entry("time", "FT", listOf(Cell(frameTime(), "00.0 ms")), SOFT, live = true))
        for (entry in extra + entries(false)) parts.add(part(entry))
        if (parts.isEmpty()) return
        // as many lines as the screen's width asks for
        val side = dp(12f)
        val gap = dp(11f)
        val insets = insets()
        val room = width - (insets?.left ?: 0) - (insets?.right ?: 0) - 16f * density - side * 2
        val lines = ArrayList<MutableList<Part>>()
        var used = 0f
        for (part in parts) {
            if (lines.isEmpty() || used + gap + part.width > room) {
                lines.add(mutableListOf(part))
                used = part.width
            } else {
                lines.last().add(part)
                used += gap + part.width
            }
        }
        val widest = lines.maxOf { row -> row.sumOf { it.width.toDouble() }.toFloat() + gap * (row.size - 1) }
        place(ceil(widest + side * 2), dp(8f) + lines.size * dp(20f))
        pane(canvas, if (lines.size == 1) box.height() / 2 else dp(14f))
        var base = box.top + dp(19f)
        for (row in lines) {
            var x = box.left + side
            for (part in row) {
                part.draw(canvas, x, base)
                x += part.width + gap
            }
            base += dp(20f)
        }
    }

    /** A reading as a part of the bar. */
    private fun part(entry: Entry): Part {
        val label = if (entry.label.isEmpty()) 0f else measure(entry.label, dp(8.5f), bold) + dp(4f)
        val dot = measure(DOT, dp(11f))
        val dots = dot * (entry.cells.size - 1)
        val written = entry.cells.map { measure(it.value, dp(11f)) }
        val kept = entry.cells.mapIndexed { at, cell ->
            if (entry.live) room("${entry.key}$at", listOf(cell.usual, cell.value), dp(11f)) else written[at]
        }
        // a label stays against its value; what is spare of the room goes in equal halves before and after the two
        val spare = (kept.sum() - written.sum()) / 2
        return Part(label + kept.sum() + dots) { c, x, base ->
            var left = x + spare
            if (entry.label.isNotEmpty()) write(c, entry.label, left, base, dp(8.5f), entry.color, bold)
            left += label
            for ((at, cell) in entry.cells.withIndex()) {
                if (at > 0) left += write(c, DOT, left, base, dp(11f), INK)
                left += write(c, cell.value, left, base, dp(11f), INK)
            }
        }
    }

    private fun panel(canvas: Canvas) {
        if (!heard) return
        val entries = entries(true)
        val head = shown(HudItem.FPS) || shown(HudItem.LOW) || shown(HudItem.FRAMETIME)
        val graph = shown(HudItem.GRAPH)
        if (!head && !graph && entries.isEmpty()) return
        val width = dp(212f)
        val height = dp(16f) + (if (head) dp(26f) else 0f) + (if (graph) dp(38f) else 0f) + entries.size * dp(16f)
        place(width, height)
        pane(canvas, dp(16f))
        val left = box.left + dp(12f)
        val right = box.right - dp(12f)
        var y = box.top + dp(8f)
        if (head) {
            val base = y + dp(20f)
            var used = 0f
            if (shown(HudItem.FPS)) {
                val number = rateWidth(dp(24f))
                write(canvas, rate(), left + number - measure(rate(), dp(24f), bold), base, dp(24f), AMBER, bold)
                used = number + dp(5f) + write(canvas, "FPS", left + number + dp(5f), base, dp(10f), SOFT, bold)
            }
            val aside = listOfNotNull(
                "1% ${low()}".takeIf { shown(HudItem.LOW) },
                frameTime().takeIf { shown(HudItem.FRAMETIME) },
            ).joinToString(" · ")
            // a wide number, "30 → 90" with frames generated, leaves no room for them
            if (left + used + dp(10f) < right - measure(aside, dp(10.5f))) write(canvas, aside, right - measure(aside, dp(10.5f)), base, dp(10.5f), SOFT)
            y += dp(26f)
        }
        if (graph) {
            graph(canvas, left, y + dp(4f), right - left, dp(28f))
            y += dp(38f)
        }
        for (entry in entries) {
            val base = y + dp(12f)
            val label = if (entry.label.isEmpty()) 0f else write(canvas, entry.label, left, base, dp(9.5f), entry.color, bold) + dp(8f)
            val value = ellipsized(entry.value, dp(11f), right - left - label)
            write(canvas, value, if (entry.label.isEmpty()) left else right - measure(value, dp(11f)), base, dp(11f), INK)
            y += dp(16f)
        }
    }

    private fun ellipsized(value: String, size: Float, room: Float): String {
        if (measure(value, size) <= room) return value
        var cut = value
        while (cut.isNotEmpty() && measure("$cut…", size) > room) cut = cut.dropLast(1)
        return "$cut…"
    }

    companion object {
        /** The renderer's state in words. */
        fun scalingText(state: Int): String {
            val times = String.format(Locale.US, "%.2f×", (state shr 8) / 100f)
            return when (state and 0xff) {
                1 -> "GSR $times"
                2 -> "Sharpen $times"
                else -> if (state shr 8 == 0) "–" else "off $times"
            }
        }

        private const val DOT = " · "
        /** How long a moving number keeps room it no longer needs. */
        private const val KEPT_MS = 20_000L
        private const val INTERVAL = 500L
        private const val SLICE_INTERVAL = 110L
        /** The phone's numbers are renewed once in this many slices, about once a second. */
        private const val SLICES = 8
        private const val GIB = 1024f * 1024f * 1024f
        private const val INK = 0xFFF5F5F7.toInt()
        private const val SOFT = 0xCCEBEBF0.toInt()
        private const val AMBER = 0xFFFFAD66.toInt()
        private const val CPU = 0xFF8FB8FF.toInt()
        private const val GPU = 0xFFC9A2FF.toInt()
        private const val RAM = 0xFF7FDCC0.toInt()
        private const val POWER = 0xFFFFD093.toInt()
        private const val COOL = 0xFF8EDB8E.toInt()
        private const val WARM = 0xFFFFC36B.toInt()
        private const val HOT = 0xFFFF7B72.toInt()
    }
}
