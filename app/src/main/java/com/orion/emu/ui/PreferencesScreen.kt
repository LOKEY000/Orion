package com.orion.emu.ui

import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Spacer
import com.orion.emu.widget.RecordingSettings
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.calculateEndPadding
import androidx.compose.foundation.layout.calculateStartPadding
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.material3.MaterialTheme
import com.orion.emu.i18n.Text
import com.orion.emu.i18n.Tr
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.unit.dp
import androidx.preference.PreferenceManager
import com.orion.emu.XrActivity
import com.orion.emu.core.ArrayUtils
import com.orion.emu.core.FileUtils
import com.orion.emu.core.OrionPaths
import com.orion.emu.library.StorageVolumes
import com.orion.emu.library.Emulator
import com.orion.emu.library.OrionFolder
import com.orion.emu.midi.MidiManager
import com.orion.emu.xenvironment.components.MicrophoneComponent
import org.json.JSONArray
import kotlin.math.roundToInt

/** A switch of Orion's own, kept the moment it is turned. */
@Composable
private fun Kept(key: String, otherwise: Boolean, title: String, icon: androidx.compose.ui.graphics.vector.ImageVector, detail: String? = null) {
    val context = LocalContext.current
    val preferences = remember { PreferenceManager.getDefaultSharedPreferences(context) }
    var on by remember { mutableStateOf(preferences.getBoolean(key, otherwise)) }
    fun set(value: Boolean) {
        on = value
        preferences.edit().putBoolean(key, value).apply()
    }
    SettingRow(title, detail = detail, icon = icon, onClick = { set(!on) }, trailing = { Toggle(on) { set(it) } })
}

/** A choice of Orion's own, kept the moment it is made: the [options] in a row, the one picked stored under [key]. */
@Composable
private fun Chosen(key: String, usual: Int, title: String, icon: androidx.compose.ui.graphics.vector.ImageVector, options: List<String>) {
    val context = LocalContext.current
    val preferences = remember { PreferenceManager.getDefaultSharedPreferences(context) }
    var selected by remember { mutableIntStateOf(preferences.getInt(key, usual).coerceIn(0, options.size - 1)) }
    Column(Modifier.padding(horizontal = 12.dp, vertical = 9.dp)) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            IconTile(icon)
            Spacer(Modifier.width(12.dp))
            Text(title, color = Ink, style = MaterialTheme.typography.bodyLarge)
        }
        Spacer(Modifier.height(10.dp))
        Segmented(options, selected, Modifier.fillMaxWidth()) {
            selected = it
            preferences.edit().putInt(key, it).apply()
        }
    }
}

/** What holds for Orion as a whole, whatever the game or container. */
@Composable
fun PreferencesScreen(model: LibraryViewModel, host: Host) {
    val context = LocalContext.current
    val preferences = remember { PreferenceManager.getDefaultSharedPreferences(context) }
    val folder = remember { OrionFolder(context) }
    var speed by remember { mutableFloatStateOf(preferences.getFloat("cursor_speed", 1f)) }
    var channels by remember {
        mutableStateOf(preferences.getString("wine_debug_channels", OrionPaths.DEFAULT_WINE_DEBUG_CHANNELS).orEmpty().split(',').filter { it.isNotBlank() })
    }
    var choosing by remember { mutableStateOf(false) }
    var languages by remember { mutableStateOf(false) }
    var reinstall by remember { mutableStateOf(false) }
    var path by remember { mutableStateOf(folder.path()) }
    var fontRevision by remember { mutableIntStateOf(0) }
    var removingFont by remember { mutableStateOf<String?>(null) }
    val fonts = remember(fontRevision, model.packageRevision) { MidiManager.getSoundFontDir(context).listFiles().orEmpty().map { it.name }.sorted() }

    fun keepChannels(next: List<String>) {
        channels = next
        preferences.edit().putString("wine_debug_channels", next.joinToString(",")).apply()
    }

    val list = rememberLazyListState()
    val screen = LocalScreenful.current
    val safe = WindowInsets.safeDrawing.asPaddingValues()
    val direction = LocalLayoutDirection.current
    val page = PaddingValues(
        start = safe.calculateStartPadding(direction) + screen.gutter, end = safe.calculateEndPadding(direction) + screen.gutter,
        top = safe.calculateTopPadding() + 10.dp, bottom = safe.calculateBottomPadding() + 16.dp,
    )
    val wide = Modifier.widthIn(max = 620.dp)

    PinnedPage(page, scrolled = { list.canScrollBackward }, header = { ScreenTitle("Orion settings", modifier = wide, onBack = { model.back() }) }) { inner ->
        LazyColumn(Modifier.fillMaxSize(), state = list, contentPadding = inner, horizontalAlignment = Alignment.CenterHorizontally, verticalArrangement = Arrangement.spacedBy(18.dp)) {
            item {
                SettingsGroup("Language", wide) {
                    val own = Tr.choice.isEmpty()
                    SettingRow(
                        "Language", icon = Icons.Globe, detail = "Orion's own words; game names and the games themselves stay as they are",
                        value = if (own) "Phone's language · ${Tr.current.name}" else Tr.current.name, onClick = { languages = true },
                    )
                }
            }
            item {
                SettingsGroup("While playing", wide) {
                    Kept("pause_resume_wine", true, "Pause games in the background", Icons.Clock, "A game waits while another app is in front")
                    Kept("high_refresh_rate_mode", false, "Highest refresh rate", Icons.Gauge, "Asks the screen for its fastest rate during games")
                    Kept("performance_boost_thermal_backoff", false, "Ease off when the phone is hot", Icons.Speed, "Orion stops holding the processor's clocks up until it has cooled")
                    if (XrActivity.isSupported()) Kept("use_xr", true, "Open games in VR", Icons.Eye)
                }
            }
            item {
                SettingsGroup("Feel", wide) {
                    var haptics by remember { mutableStateOf(Feel.haptics(context)) }
                    var sounds by remember { mutableStateOf(Feel.sounds(context)) }
                    SettingRow(
                        "Haptic feedback", icon = Icons.Vibrate, detail = "A soft tick under the finger, firmer for choices, and a rise when something is done",
                        onClick = { haptics = !haptics; Feel.setHaptics(context, haptics) },
                        trailing = { Toggle(haptics) { haptics = it; Feel.setHaptics(context, it) } },
                    )
                    SettingRow(
                        "Interface sounds", icon = Icons.Speaker, detail = "Quiet clicks and chimes. They follow the phone's silent mode and are never heard in a game",
                        onClick = { sounds = !sounds; Feel.setSounds(context, sounds) },
                        trailing = { Toggle(sounds) { sounds = it; Feel.setSounds(context, it) } },
                    )
                }
            }
            item {
                SettingsGroup("Recording", wide) {
                    Chosen(RecordingSettings.SIDE, RecordingSettings.USUAL_SIDE, "Resolution", Icons.Film, listOf("540p", "720p", "1080p"))
                    Chosen(RecordingSettings.FRAME_RATE, RecordingSettings.USUAL_FPS, "Frames a second", Icons.Gauge, listOf("24", "30", "60"))
                    Chosen(RecordingSettings.QUALITY, RecordingSettings.USUAL_RATE, "Quality", Icons.Speed, listOf("Low", "Standard", "High"))
                    Chosen(RecordingSettings.CODEC, 0, "Video format", Icons.Sliders, listOf("H.264", "H.265 (smaller files)"))
                    Kept(RecordingSettings.SOUND, true, "Record the game's sound", Icons.Speaker, "Works with Orion's usual sound (PulseAudio)")
                    Kept(RecordingSettings.HUD, false, "Performance display in recordings", Icons.Gauge, "Draws the frame rate and other readings into the video")
                    Kept(RecordingSettings.BADGE, true, "Recording timer", Icons.Record, "A small clock you can move; tap it for pause, screenshot and stop")
                }
            }
            item {
                SettingsGroup("Voice chat", wide) {
                    var microphone by remember {
                        // an "on" whose permission was taken away is not kept: granting it again must not switch the microphone on unasked
                        val on = preferences.getBoolean("microphone_for_games", false) && MicrophoneComponent.allowed(context)
                        preferences.edit().putBoolean("microphone_for_games", on).apply()
                        mutableStateOf(on)
                    }
                    var refused by remember { mutableStateOf(false) }
                    fun turn(on: Boolean) {
                        if (!on) {
                            microphone = false
                            preferences.edit().putBoolean("microphone_for_games", false).apply()
                        } else if (MicrophoneComponent.allowed(context)) {
                            microphone = true
                            refused = false
                            preferences.edit().putBoolean("microphone_for_games", true).apply()
                        } else host.requestMicrophone { granted ->
                            microphone = granted
                            refused = !granted
                            preferences.edit().putBoolean("microphone_for_games", granted).apply()
                        }
                    }
                    SettingRow(
                        "Microphone for games", icon = Icons.Speaker, onClick = { turn(!microphone) }, trailing = { Toggle(microphone) { turn(it) } },
                        detail = if (refused) "Android did not allow it. Allow the microphone for Orion in the phone's settings."
                        else "Games see it as a Windows recording device. It is open only while a game records from it, and the in-game menu mutes it.",
                    )
                }
            }
            item {
                SettingsGroup("Mouse", wide) {
                    Kept("cursor_lock", true, "Keep a mouse inside the game", Icons.Mouse, "A connected mouse is captured while a game runs")
                    Column(Modifier.padding(bottom = 6.dp)) {
                        SettingRow("Pointer speed", value = "${(speed * 100).roundToInt()} %", icon = Icons.Pointer)
                        GlassSlider(
                            speed, { speed = (it * 20).roundToInt() / 20f }, Modifier.padding(horizontal = 18.dp), range = 0.1f..2f,
                            onDone = { preferences.edit().putFloat("cursor_speed", speed).apply() },
                        )
                    }
                }
            }
            item {
                SettingsGroup("Android", wide) {
                    Kept("share_android_clipboard", false, "Share the clipboard with games", Icons.Copy)
                    Kept("open_with_android_browser", false, "Open web links in your browser", Icons.Globe, "Instead of the browser inside Wine")
                    Kept("enable_file_provider", true, "Show Orion's files to other apps", Icons.Open, "In Android's file picker. Changes after Orion restarts.")
                }
            }
            item {
                SettingsGroup("Processor presets", wide) {
                    Emulator.entries.forEach { emulator ->
                        SettingRow("${emulator.title} presets", detail = "What new containers start with, and your own", mark = if (emulator == Emulator.FEXCORE) Mark.FEX else Mark.BOX64, onClick = { model.open(Screen.Presets(emulator)) })
                    }
                }
            }
            item {
                SettingsGroup("MIDI instruments", wide) {
                    SettingRow("Built in", icon = Icons.Note)
                    fonts.forEach { name ->
                        SettingRow(name, icon = Icons.Note, trailing = { RoundButton(Icons.Trash, "Remove $name", size = 34.dp) { removingFont = name } })
                    }
                    SettingRow("Add a sound font", detail = "An .sf2 file", icon = Icons.Add, onClick = { host.pickFile { model.addSoundFont(it) { fontRevision++ } } })
                }
            }
            item {
                SettingsGroup("Files", wide) {
                    SettingRow("Orion folder", detail = "Where exports and logs are written", value = StorageVolumes.placeLabel(context, java.io.File(path)), icon = Icons.Folder, onClick = {
                        host.pickFolder {
                            if (folder.choose(it)) path = folder.path() else model.message = "Choose a readable folder on phone, SD card, or USB drive"
                        }
                    }, own = if (path != OrionPaths.DEFAULT_ORION_PATH) ({
                        folder.reset()
                        path = folder.path()
                    }) else null)
                }
            }
            item {
                SettingsGroup("Troubleshooting", wide) {
                    Kept("enable_wine_debug", false, "Wine log", Icons.Terminal, "Slows games down and can show file names; turn on only to look into a problem")
                    SettingRow("Wine log channels", value = channels.joinToString(", ").ifEmpty { "None" }, icon = Icons.Lines, variable = "WINEDEBUG", onClick = { choosing = true })
                    Kept("enable_box64_logs", false, "Box64 log", Icons.Terminal)
                    SettingRow("Reinstall system files", detail = "Unpacks Orion's Linux files again", icon = Icons.Sync, onClick = { reinstall = true })
                }
            }
        }
    }

    removingFont?.let { name ->
        GlassDialog(
            "Remove $name?", { removingFont = null },
            actions = {
                ButtonRow {
                    GlassButton("Cancel") { removingFont = null }
                    GlassButton("Remove", tint = Danger) {
                        MidiManager.removeSF2File(context, name)
                        removingFont = null
                        fontRevision++
                    }
                }
            },
        ) {
        }
    }
    if (choosing) {
        val all = remember {
            runCatching { ArrayUtils.toStringArray(JSONArray(FileUtils.readString(context, "wine_debug_channels.json"))).toList() }.getOrDefault(emptyList())
        }
        var term by remember { mutableStateOf("") }
        // the chosen ones lead the list; their places are settled when it opens, so that no line moves under the finger
        val ordered = remember { channels.sorted() + all.filter { it !in channels } }
        val found = remember(term) { ordered.filter { it.contains(term.trim(), ignoreCase = true) } }
        GlassDialog("Wine log channels", { choosing = false }, scrolls = false) {
            GlassField(term, { term = it }, "Search", icon = Icons.Search)
            Spacer(Modifier.height(8.dp))
            LazyColumn(Modifier.heightIn(max = 420.dp)) {
                if (term.isBlank()) item {
                    SettingRow("Usual channels", detail = OrionPaths.DEFAULT_WINE_DEBUG_CHANNELS.replace(",", ", "), icon = Icons.Sync, onClick = { keepChannels(OrionPaths.DEFAULT_WINE_DEBUG_CHANNELS.split(',')) })
                }
                items(found, key = { it }) { channel ->
                    val on = channel in channels
                    SettingRow(channel, onClick = { keepChannels(if (on) channels - channel else channels + channel) }, trailing = { Tick(on) })
                }
            }
        }
    }
    if (languages) GlassDialog("Language", { languages = false }) {
        // each language is written in its own letters, which is how a person finds theirs
        SettingRow("Phone's language", onClick = { Tr.choose(""); languages = false }, trailing = { Tick(Tr.choice.isEmpty()) })
        for (language in Tr.available) {
            SettingRow(language.name, onClick = { Tr.choose(language.code); languages = false }, trailing = { Tick(Tr.choice == language.code) })
        }
    }
    if (reinstall) GlassDialog(
        "Reinstall system files?", { reinstall = false },
        actions = {
            ButtonRow {
                GlassButton("Cancel") { reinstall = false }
                GlassButton("Reinstall", Modifier, tint = Danger) {
                    reinstall = false
                    model.installSystem(again = true)
                }
            }
        },
    ) {
        Text(
            "Orion's Linux files are deleted and unpacked again. Your containers and games stay.",
            Modifier.padding(horizontal = 6.dp), color = InkSoft, style = MaterialTheme.typography.bodyMedium,
        )
    }
    Spacer(Modifier.fillMaxWidth())
}
