// NHL24 PC launcher. Built with the C# compiler that ships with Windows (.NET Framework 4.x, C# 5),
// see build_launcher.ps1. Two views:
//   Simple   – ready check (game files, saves, GPU, controls), quick settings, PKG installation,
//              PLAY button
//   Advanced – keyboard bindings over a DualShock 4 picture and the full display settings
// Writes the port's own files:
//   user\config.json              (GPU section: window size, fullscreen, present mode, FSR/RCAS;
//                                  General section: neo_mode (red-zone protection is always on);
//                                  Launcher section: language)
//   user\input_config\default.ini (keyboard bindings; controller bindings stay 1:1)
//   user\game_path.txt            (eboot.bin of a game folder other than game\ next to the exe)
// PKG installation runs "nhl24.exe --extract-pkg <file> --extract-to <game folder>" and follows
// its "progress" lines (see nhlport/src/core/file_format/pkg_extract.h).
using System;
using System.Collections;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Globalization;
using System.IO;
using System.Management;
using System.Text;
using System.Web.Script.Serialization;
using System.Windows.Forms;

namespace NhlPort
{
    // ------------------------------------------------------------------ localisation
    public static class Loc
    {
        public static int Lang = 0; // 0 = Slovak, 1 = English
        static readonly Dictionary<string, string[]> texts = new Dictionary<string, string[]>
        {
            { "simple", new[] { "Jednoduchý", "Simple" } },
            { "advanced", new[] { "Rozšírený", "Advanced" } },
            { "ready", new[] { "KONTROLA PRIPRAVENOSTI", "READY CHECK" } },
            { "quick", new[] { "RÝCHLE NASTAVENIA", "QUICK SETTINGS" } },
            { "game_ok", new[] { "Hra: NHL 24 v{0} v {1}", "Game: NHL 24 v{0} in {1}" } },
            { "game_upd", new[] { " + aktualizácia v{0}", " + update v{0}" } },
            { "game_missing", new[] { "Súbory hry sa nenašli – nainštaluj ich z PKG", "Game files not found – install them from a PKG" } },
            { "saves_ok", new[] { "Uložené pozície: {0} v {1}", "Saves: {0} in {1}" } },
            { "saves_none", new[] { "Zatiaľ žiadne uložené pozície: hra ich vytvorí v {0}", "No saves yet: the game creates them in {0}" } },
            { "gpu", new[] { "Grafická karta: {0}", "Graphics card: {0}" } },
            { "gpu_unknown", new[] { "Grafická karta: nezistená", "Graphics card: not detected" } },
            { "controls_default", new[] { "Ovládanie: predvolené klávesy, gamepad 1:1 (upraviť v Rozšírenom)", "Controls: default keys, gamepad 1:1 (edit in Advanced)" } },
            { "controls_custom", new[] { "Ovládanie: vlastné klávesy, gamepad 1:1", "Controls: custom keys, gamepad 1:1" } },
            { "open_folder", new[] { "Otvoriť priečinok", "Open folder" } },
            { "profile_name", new[] { "Názov miestneho profilu", "Local profile name" } },
            { "profile_name_invalid", new[] { "Zadajte názov profilu s dĺžkou 1 až 16 bajtov UTF-8 bez riadiacich znakov.", "Enter a profile name of 1 to 16 UTF-8 bytes without control characters." } },
            { "hint", new[] { "Gamepad (Xbox / DualShock) funguje automaticky; klávesy sa dajú zmeniť v Rozšírenom. Diagnostika hry je vypnutá (zapne ju premenná NHLPORT_DIAG=1).", "A gamepad (Xbox / DualShock) works automatically; keys can be changed in Advanced. Game diagnostics are off (NHLPORT_DIAG=1 enables them)." } },
            { "game_folder", new[] { "Priečinok hry", "Game folder" } },
            { "browse", new[] { "Prehľadávať…", "Browse…" } },
            { "install_pkg", new[] { "Inštalovať z PKG…", "Install from PKG…" } },
            { "pkg_req", new[] { "Potrebuje PKG základnej hry NHL 24 v01.00 (CUSA37933 alebo CUSA37934). Update neinštaluj: s v1.6 hra zamrzne pri prvom vhadzovaní.",
                                  "Needs the NHL 24 base game PKG v01.00 (CUSA37933 or CUSA37934). Do not install the update: v1.6 freezes at the first puck drop." } },
            { "output", new[] { "Výstup", "Output" } },
            { "display_mode", new[] { "Režim zobrazenia", "Display mode" } },
            { "windowed", new[] { "Okno", "Windowed" } },
            { "borderless", new[] { "Celá obrazovka (bez rámu)", "Borderless fullscreen" } },
            { "exclusive", new[] { "Celá obrazovka (exkluzívna)", "Exclusive fullscreen" } },
            { "upscaler", new[] { "Upscaler", "Upscaler" } },
            { "ups_off", new[] { "Vypnutý (bilineárne)", "Off (bilinear)" } },
            { "ups_fsr", new[] { "FSR", "FSR" } },
            { "ups_fsr_rcas", new[] { "FSR + RCAS zaostrenie", "FSR + RCAS sharpening" } },
            { "ups_dlss_qual", new[] { "DLSS (Kvalita)", "DLSS (Quality)" } },
            { "ups_dlss_bal", new[] { "DLSS (Vyvážené)", "DLSS (Balanced)" } },
            { "ups_dlss_perf", new[] { "DLSS (Výkon)", "DLSS (Performance)" } },
            { "ups_dlss_ultra", new[] { "DLSS (Ultra výkon)", "DLSS (Ultra Performance)" } },
            { "ups_dlss_dlaa", new[] { "DLSS (DLAA natívne, nahrádza vyhladzovanie hry)", "DLSS (DLAA native, replaces the game's anti-aliasing)" } },
            { "ups_support_hint", new[] { "DLSS = RTX 20/30/40/50 • FSR = všetky GPU", "DLSS = RTX 20/30/40/50 only • FSR = All GPUs" } },
            { "dlss_supported_gpus", new[] { "Podpora: Vyžaduje NVIDIA GeForce RTX (rad 20xx, 30xx, 40xx, 50xx s Tensor jadrami). Karty GTX a AMD DLSS nepodporujú – použite FSR.",
                                             "Support: Requires NVIDIA GeForce RTX (20, 30, 40, 50 series with Tensor cores). GTX and AMD GPUs do not support DLSS – use AMD FSR." } },
            { "fsr_supported_gpus", new[] { "Podpora: Univerzálny – funguje na všetkých kartách (NVIDIA GTX / RTX, AMD Radeon, Intel Arc).",
                                            "Support: Universal – supported on all graphics cards (NVIDIA GTX / RTX, AMD Radeon, Intel Arc)." } },
            { "sharpness", new[] { "Zaostrenie", "Sharpness" } },
            { "sharpen_mode", new[] { "Zaostrenie:", "Sharpening:" } },
            { "sharpen_builtin", new[] { "Vstavané (RCAS)", "Built-in (RCAS)" } },
            { "sharpen_reshade", new[] { "ReShade (vlastné efekty)", "ReShade (your own effects)" } },
            { "sharpen_reshade_missing", new[] { "ReShade nie je nainštalovaný (reshade.me).", "ReShade is not installed (reshade.me)." } },
                        { "lod_bias", new[] { "Ostrosť textúr (LOD):", "Texture crispness (LOD):" } },
            { "lod_bias_0", new[] { "Štandardná (0.0)", "Standard (0.0)" } },
            { "lod_bias_1", new[] { "Jemná (-0.10) [Odporúčané]", "Subtle (-0.10) [Recommended]" } },
            { "lod_bias_2", new[] { "Ostrá (-0.25)", "Sharp (-0.25)" } },
            { "lod_bias_desc", new[] { "Čistejšie detaily dresov a ľadu.", "Crisper jersey and ice details." } },
            { "aniso", new[] { "16x anizotropné filtrovanie", "16x anisotropic filtering" } },
            { "aniso_desc", new[] { "Ostrejšie textúry pod uhlom (ľad, mantinely). Prakticky bez straty FPS.", "Sharper textures at an angle (ice, boards). Virtually no FPS cost." } },
            { "neo_mode_label", new[] { "PS4 Pro režim (vyššia kvalita grafiky)", "PS4 Pro mode (higher quality graphics)" } },
            { "neo_mode_desc", new[] { "Zapína vylepšenú grafiku Frostbite enginu pre PS4 Pro (vyššie rozlíšenie tieňov a odleskov). Vypni pre základný PS4 režim.",
                                      "Enables enhanced Frostbite engine graphics for PS4 Pro (higher resolution shadows & reflections). Uncheck for standard base PS4 mode." } },
            { "vsync_label", new[] { "VSync (bez trhania obrazu)", "VSync (no screen tearing)" } },
            { "high_gfx_label", new[] { "Vysoká grafika (ostrejšie tiene a odrazy)", "High graphics (sharper shadows & reflections)" } },
            { "ultra_shadows_label", new[] { "Ultra tiene (2x rozlíšenie)", "Ultra shadows (2x resolution)" } },
            { "ultra_shadows_desc", new[] { "Dvojnásobné rozlíšenie tieňov. V náročných detailných záberoch stojí 1-2 ms GPU a môže krátko znížiť FPS.", "Doubles shadow map resolution. Costs 1-2 ms of GPU time in heavy close-up scenes and can briefly dip below 60 FPS." } },
            { "high_gfx_desc", new[] { "Ostrejšie odrazy na ľade a skle, kontaktné tiene, efekty v plnom rozlíšení. Bez straty FPS. Prejaví sa po spustení hry.", "Sharper ice and glass reflections, contact shadows, full-resolution effects. No FPS cost. Applies at game start." } },
            { "aniso_label", new[] { "16x anizotropné filtrovanie (ostrejší ľad a mantinely)", "16x anisotropic filtering (sharper ice & boards)" } },
            { "vsync", new[] { "VSync", "VSync" } },
            { "vsync_desc", new[] { "Synchronizácia s obnovovacou frekvenciou (bez trhania, mierne vyššia odozva).", "Synchronises with the refresh rate (no tearing, slightly more input lag)." } },
            { "stretch_to_fill", new[] { "Vyplniť 21:9 ultrawide (bez čiernych pruhov)", "Stretch to fill 21:9 ultrawide (no black bars)" } },
            { "stretch_to_fill_desc", new[] { "Vykreslí hru aj DLSS na celú šírku monitora bez bočných pruhov. Ideálne pre 3440x1440.",
                                             "Renders the game and DLSS across the full screen with zero black bars. Ideal for 3440x1440." } },
            { "lang", new[] { "Jazyk launchera", "Launcher language" } },
            { "play", new[] { "HRAŤ", "PLAY" } },
            { "save", new[] { "Uložiť", "Save" } },
            { "saved", new[] { "Uložené", "Saved" } },
            { "no_exe", new[] { "nhl24.exe sa nenašiel vedľa launchera:\n{0}", "nhl24.exe was not found next to the launcher:\n{0}" } },
            { "save_fail", new[] { "Nepodarilo sa uložiť nastavenia:\n{0}", "Could not save the settings:\n{0}" } },
            { "pkg_title", new[] { "Inštalácia PKG", "PKG installation" } },
            { "pkg_reading", new[] { "Čítam balík…", "Reading the package…" } },
            { "pkg_extracting", new[] { "Rozbaľujem {0}", "Extracting {0}" } },
            { "pkg_progress", new[] { "{0} / {1} MB   •   {2} / {3} súborov", "{0} / {1} MB   •   {2} / {3} files" } },
            { "pkg_done", new[] { "Hotovo: {0} nainštalovaný do {1}", "Done: {0} installed into {1}" } },
            { "pkg_error", new[] { "Inštalácia zlyhala: {0}", "Installation failed: {0}" } },
            { "pkg_wrong", new[] { "Tento balík je {0} ({1}), port potrebuje NHL 24 (CUSA37933 alebo CUSA37934).", "This package is {0} ({1}); the port needs NHL 24 (CUSA37933 or CUSA37934)." } },
            { "pkg_kind_base", new[] { "základná hra", "base game" } },
            { "pkg_kind_patch", new[] { "aktualizácia", "update" } },
            { "pkg_kind_other", new[] { "iný obsah", "other content" } },
            { "pkg_confirm", new[] { "{0}: {1} v{2}, {3} MB.\n\nCieľ: {4}\n\nPokračovať?", "{0}: {1} v{2}, {3} MB.\n\nTarget: {4}\n\nContinue?" } },
            { "cancel", new[] { "Zrušiť", "Cancel" } },
            { "close", new[] { "Zavrieť", "Close" } },
            { "cancelled", new[] { "Inštalácia zrušená.", "Installation cancelled." } },
            { "tab_controls", new[] { "Ovládanie", "Controls" } },
            { "tab_diagnostics", new[] { "Diagnostika", "Diagnostics" } },
            { "diag_title", new[] { "Diagnostika hry", "Game diagnostics" } },
            { "diag_description", new[] { "Spustí hru s diagnostikou. Stlačte F1 pri spomalení.", "Start the game with diagnostics. Press F1 when you notice a slowdown." } },
            { "diag_marker_only", new[] { "F1 iba označí čas (bez snímok a výpisov GPU)", "F1 marks timing only (no screenshots or GPU dumps)" } },
            { "diag_play", new[] { "Hrať s diagnostikou", "Play with diagnostics" } },
            { "diag_record_on_play", new[] { "Zaznamenávať výkon pri každom spustení", "Record performance on every Play" } },
            { "diag_logs", new[] { "Otvoriť záznamy", "Open logs" } },
            { "diag_captures", new[] { "Otvoriť snímky", "Open captures" } },
            { "diag_fps", new[] { "Zobraziť FPS v hre", "Show FPS overlay in-game" } },
            { "diag_running", new[] { "Diagnostická relácia už beží.", "A diagnostic session is already running." } },
            { "diag_open_failed", new[] { "Priečinok sa nepodarilo otvoriť:\n{0}", "Could not open the folder:\n{0}" } },
            { "play_failed", new[] { "Hru sa nepodarilo spustiť:\n{0}", "Could not start the game:\n{0}" } },
            { "tab_display", new[] { "Zobrazenie", "Display" } },
            { "pad_hint", new[] { "Klikni na tlačidlo na obrázku (alebo riadok vpravo) a stlač klávesu, ktorú chceš priradiť. Esc = zrušiť. Gamepad (Xbox / DualShock) funguje automaticky, tlačidlá sú mapované 1:1.",
                                   "Click a button in the picture (or a row on the right) and press the key to assign. Esc = cancel. A gamepad (Xbox / DualShock) works automatically, buttons map 1:1." } },
            { "col_action", new[] { "Akcia (PS4)", "Action (PS4)" } },
            { "col_key", new[] { "Klávesa", "Key" } },
            { "defaults", new[] { "Predvolené klávesy", "Default keys" } },
            { "press_key", new[] { "Stlač klávesu pre: {0}   (Esc = zrušiť)", "Press a key for: {0}   (Esc = cancel)" } },
            { "key_unusable", new[] { "Túto klávesu nie je možné použiť, skús inú.", "This key cannot be used, try another one." } },
            { "resolution", new[] { "Rozlíšenie okna / obrazovky:", "Window / screen resolution:" } },
            { "loading_indicator", new[] { "Zobraziť „Načítava sa...“ počas spúšťania hry", "Show \"Loading...\" while the game starts" } },
            { "fps_cap", new[] { "Limit FPS:", "Frame rate cap (FPS):" } },
            { "fps_cap_desc", new[] { "Maximálna snímková frekvencia hry. 120 vyžaduje rýchly procesor; ak je hra nerovnomerná, skúste 60 alebo 90.", "Maximum frame rate of the game. 120 needs a fast CPU; if frames are uneven, try 60 or 90." } },
            { "fsr_group", new[] { "AMD FidelityFX Super Resolution (FSR)", "AMD FidelityFX Super Resolution (FSR)" } },
            { "fsr_box", new[] { "FSR upscaling na rozlíšenie okna", "FSR upscaling to the window resolution" } },
            { "rcas_box", new[] { "RCAS zaostrenie", "RCAS sharpening" } },
            { "dlss_group", new[] { "NVIDIA Deep Learning Super Sampling (DLSS)", "NVIDIA Deep Learning Super Sampling (DLSS)" } },
            { "dlss_box", new[] { "DLSS AI upscaling", "DLSS AI upscaling" } },
            { "dlss_quality", new[] { "Režim kvality:", "Quality mode:" } },
            { "dlss_dlaa_item", new[] { "DLAA (natívne, nahrádza vyhladzovanie hry)", "DLAA (native, replaces the game's anti-aliasing)" } },
            { "dlss_qual_item", new[] { "Kvalita (odporúčané)", "Quality (recommended)" } },
            { "dlss_bal_item", new[] { "Vyvážené", "Balanced" } },
            { "dlss_perf_item", new[] { "Výkon", "Performance" } },
            { "dlss_ultra_item", new[] { "Ultra výkon", "Ultra Performance" } },
            { "display_note", new[] { "Hra vykresľuje natívne 1920x1080 (ako na PS4) a výstup sa škáluje na zvolené okno alebo obrazovku. FSR a DLSS zlepšujú ostrosť pri väčších rozlíšeniach (1440p, 4K). Interné rozlíšenie hry sa nemení, aby sa nerozbilo rozloženie obrazu a menu.",
                                       "The game renders at its native 1920x1080 (as on the PS4) and the output is scaled to the chosen window or screen. FSR and DLSS improve sharpness at larger resolutions (1440p, 4K). The internal resolution stays fixed so the picture and menu layout stay intact." } },
            { "version_line", new[] { "Windows  •  v{0}", "Windows  •  v{0}" } },
            { "game_line", new[] { "{0}  •  verzia hry {1}", "{0}  •  game version {1}" } },
            { "game_line_none", new[] { "CUSA37933 / CUSA37934  •  hra nie je nainštalovaná", "CUSA37933 / CUSA37934  •  game not installed" } },
        };

        public static string T(string key)
        {
            string[] v;
            if (texts.TryGetValue(key, out v)) return v[Math.Min(Lang, v.Length - 1)];
            return key;
        }

        public static string F(string key, params object[] args)
        {
            return string.Format(T(key), args);
        }
    }

    // ------------------------------------------------------------------ small controls
    public class GlassPanel : Panel
    {
        public Color Fill = Theme.Surface;
        public Color Border = Theme.Border;
        public int Radius = 10;

        public GlassPanel()
        {
            SetStyle(ControlStyles.SupportsTransparentBackColor | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.AllPaintingInWmPaint | ControlStyles.UserPaint | ControlStyles.ResizeRedraw, true);
            BackColor = Color.Transparent;
        }

        protected override void OnPaintBackground(PaintEventArgs e)
        {
            base.OnPaintBackground(e); // parent's background (the arena picture) through the transparency
            e.Graphics.SmoothingMode = SmoothingMode.AntiAlias;
            var rect = new Rectangle(0, 0, Width - 1, Height - 1);
            using (var path = Rounded(rect, Radius))
            using (var brush = new SolidBrush(Fill))
            using (var pen = new Pen(Border, 1f))
            {
                e.Graphics.FillPath(brush, path);
                e.Graphics.DrawPath(pen, path);
            }
        }

        public static GraphicsPath Rounded(Rectangle r, int radius)
        {
            var path = new GraphicsPath();
            int d = radius * 2;
            path.AddArc(r.X, r.Y, d, d, 180, 90);
            path.AddArc(r.Right - d, r.Y, d, d, 270, 90);
            path.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90);
            path.AddArc(r.X, r.Bottom - d, d, d, 90, 90);
            path.CloseFigure();
            return path;
        }
    }

    public class TransparentLabel : Label
    {
        public TransparentLabel()
        {
            SetStyle(ControlStyles.SupportsTransparentBackColor | ControlStyles.OptimizedDoubleBuffer, true);
            BackColor = Color.Transparent;
            ForeColor = Color.White;
        }
    }

    public class SectionTitle : Control
    {
        public SectionTitle()
        {
            SetStyle(ControlStyles.SupportsTransparentBackColor | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.AllPaintingInWmPaint | ControlStyles.UserPaint, true);
            BackColor = Color.Transparent;
            Height = 46;
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            e.Graphics.SmoothingMode = SmoothingMode.AntiAlias;
            e.Graphics.TextRenderingHint = System.Drawing.Text.TextRenderingHint.ClearTypeGridFit;
            TextRenderer.DrawText(e.Graphics, Text, Theme.Section, new Point(0, 1), Theme.FieldText);
            using (var pen = new Pen(Theme.Border))
                e.Graphics.DrawLine(pen, 0, Height - 4, Width, Height - 4);
        }
    }

    // One row of the ready check: a check box icon (orange = ok, grey = missing) and a text.
    public class CheckRow : Control
    {
        public bool Ok = true;

        public CheckRow()
        {
            SetStyle(ControlStyles.SupportsTransparentBackColor | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.AllPaintingInWmPaint | ControlStyles.UserPaint, true);
            BackColor = Color.Transparent;
            Height = 44;
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            e.Graphics.SmoothingMode = SmoothingMode.AntiAlias;
            var box = new Rectangle(4, 6, 22, 22);
            using (var brush = new SolidBrush(Ok ? Theme.Accent : Color.FromArgb(70, 88, 118)))
            using (var path = GlassPanel.Rounded(box, 4))
                e.Graphics.FillPath(brush, path);
            if (Ok)
            {
                using (var pen = new Pen(Theme.Canvas, 2.5f))
                    e.Graphics.DrawLines(pen, new[] { new Point(9, 17), new Point(13, 22), new Point(21, 11) });
            }
            else
            {
                using (var pen = new Pen(Color.White, 2.5f))
                {
                    e.Graphics.DrawLine(pen, 10, 12, 20, 22);
                    e.Graphics.DrawLine(pen, 20, 12, 10, 22);
                }
            }
            var textRect = new Rectangle(36, 0, Width - 40, Height);
            TextRenderer.DrawText(e.Graphics, Text, Font, textRect, Color.White,
                TextFormatFlags.WordBreak | TextFormatFlags.VerticalCenter | TextFormatFlags.Left);
        }
    }

    // Transparent slider (a WinForms TrackBar cannot sit on the translucent panel without a box).
    public class GlassSlider : Control
    {
        int minimum = 0, maximum = 1000, current = 0;
        bool dragging;
        public event EventHandler ValueChanged;

        public GlassSlider()
        {
            SetStyle(ControlStyles.SupportsTransparentBackColor | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.AllPaintingInWmPaint | ControlStyles.UserPaint | ControlStyles.ResizeRedraw, true);
            BackColor = Color.Transparent;
            Cursor = Cursors.Hand;
            Height = 28;
            TabStop = true;
        }

        public int Minimum { get { return minimum; } set { minimum = value; Value = current; } }
        public int Maximum { get { return maximum; } set { maximum = value; Value = current; } }
        public int Value
        {
            get { return current; }
            set
            {
                int v = Math.Max(minimum, Math.Min(maximum, value));
                if (v == current) return;
                current = v;
                Invalidate();
                if (ValueChanged != null) ValueChanged(this, EventArgs.Empty);
            }
        }

        const int Pad = 10;

        float Fraction { get { return maximum > minimum ? (current - minimum) / (float)(maximum - minimum) : 0f; } }

        void SetFromX(int x)
        {
            float f = (x - Pad) / (float)Math.Max(1, Width - 2 * Pad);
            Value = minimum + (int)Math.Round(Math.Max(0f, Math.Min(1f, f)) * (maximum - minimum));
        }

        protected override void OnMouseDown(MouseEventArgs e)
        {
            base.OnMouseDown(e);
            if (!Enabled || e.Button != MouseButtons.Left) return;
            dragging = true;
            Focus();
            SetFromX(e.X);
        }

        protected override void OnMouseMove(MouseEventArgs e)
        {
            base.OnMouseMove(e);
            if (dragging) SetFromX(e.X);
        }

        protected override void OnMouseUp(MouseEventArgs e)
        {
            base.OnMouseUp(e);
            dragging = false;
        }

        protected override bool IsInputKey(Keys keyData)
        {
            return keyData == Keys.Left || keyData == Keys.Right || base.IsInputKey(keyData);
        }

        protected override void OnKeyDown(KeyEventArgs e)
        {
            base.OnKeyDown(e);
            int step = Math.Max(1, (maximum - minimum) / 40);
            if (e.KeyCode == Keys.Left) { Value -= step; e.Handled = true; }
            else if (e.KeyCode == Keys.Right) { Value += step; e.Handled = true; }
        }

        protected override void OnEnabledChanged(EventArgs e)
        {
            base.OnEnabledChanged(e);
            Invalidate();
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            e.Graphics.SmoothingMode = SmoothingMode.AntiAlias;
            int cy = Height / 2;
            int x0 = Pad, x1 = Width - Pad;
            int xv = x0 + (int)((x1 - x0) * Fraction);
            var trackColor = Enabled ? Color.FromArgb(90, 255, 255, 255) : Color.FromArgb(50, 255, 255, 255);
            var fillColor = Enabled ? Theme.Accent : Color.FromArgb(110, 110, 120);
            using (var brush = new SolidBrush(trackColor))
            using (var path = GlassPanel.Rounded(new Rectangle(x0, cy - 3, x1 - x0, 6), 3))
                e.Graphics.FillPath(brush, path);
            if (xv - x0 > 6)
            {
                using (var brush = new SolidBrush(fillColor))
                using (var path = GlassPanel.Rounded(new Rectangle(x0, cy - 3, xv - x0, 6), 3))
                    e.Graphics.FillPath(brush, path);
            }
            for (int i = 0; i <= 4; i++)
            {
                int tx = x0 + (x1 - x0) * i / 4;
                using (var pen = new Pen(Color.FromArgb(110, 255, 255, 255)))
                    e.Graphics.DrawLine(pen, tx, cy + 7, tx, cy + 11);
            }
            using (var brush = new SolidBrush(Enabled ? Color.White : Color.FromArgb(170, 170, 180)))
                e.Graphics.FillEllipse(brush, xv - 8, cy - 8, 16, 16);
            using (var pen = new Pen(fillColor, 2f))
                e.Graphics.DrawEllipse(pen, xv - 8, cy - 8, 16, 16);
        }
    }

    public class FlatButton : Button
    {
        public bool Accent = false;

        public FlatButton()
        {
            FlatStyle = FlatStyle.Flat;
            SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer, true);
            FlatAppearance.BorderSize = 1;
            FlatAppearance.BorderColor = Theme.Border;
            FlatAppearance.MouseOverBackColor = Theme.ButtonHover;
            FlatAppearance.MouseDownBackColor = Theme.ButtonDown;
            BackColor = Theme.Button;
            ForeColor = Color.White;
            Font = new Font("Segoe UI", 10f);
            Cursor = Cursors.Hand;
            Height = 34;
        }

        public void SetAccent(bool on)
        {
            Accent = on;
            BackColor = on ? Theme.Accent : Theme.Button;
            FlatAppearance.BorderColor = on ? Theme.Accent : Theme.Border;
            ForeColor = on ? Theme.Canvas : Theme.FieldText;
            FlatAppearance.MouseOverBackColor = on ? Theme.AccentHover : Theme.ButtonHover;
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            if (Enabled)
            {
                base.OnPaint(e);
                return;
            }
            e.Graphics.Clear(Theme.Field);
            using (var border = new Pen(Theme.Border))
                e.Graphics.DrawRectangle(border, 0, 0, Width - 1, Height - 1);
            TextRenderer.DrawText(e.Graphics, Text, Font, ClientRectangle, Theme.Muted,
                TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter);
        }
    }


    public class SettingsNavigation : Panel
    {
        readonly FlowLayoutPanel navigation = new FlowLayoutPanel { Dock = DockStyle.Top, Height = 46, WrapContents = false };
        readonly Panel content = new Panel { Dock = DockStyle.Fill };
        FlatButton selectedButton;

        public SettingsNavigation()
        {
            BackColor = Theme.Surface;
            Controls.Add(content);
            Controls.Add(navigation);
        }

        public void AddPage(Panel page, Action onSelected = null)
        {
            var button = new FlatButton { Text = page.Text, Width = 132, Height = 34,
                Margin = new Padding(0, 2, 8, 0) };
            navigation.Controls.Add(button);
            page.Dock = DockStyle.Fill;
            page.AutoScroll = true;
            page.Visible = false;
            content.Controls.Add(page);
            EventHandler select = delegate
            {
                if (selectedButton == button) return;
                foreach (Control other in content.Controls) other.Visible = other == page;
                if (selectedButton != null) selectedButton.SetAccent(false);
                selectedButton = button;
                selectedButton.SetAccent(true);
                if (onSelected != null) onSelected();
            };
            button.Click += select;
            if (selectedButton == null) select(button, EventArgs.Empty);
        }
    }

    public static class Theme
    {
        public static readonly Color Canvas = Color.FromArgb(5, 20, 48);
        public static readonly Color CanvasLow = Color.FromArgb(11, 37, 80);
        public static readonly Color Surface = Color.FromArgb(12, 33, 72);
        public static readonly Color Border = Color.FromArgb(46, 82, 138);
        public static readonly Color Accent = Color.FromArgb(255, 184, 28);
        public static readonly Color AccentHover = Color.FromArgb(255, 207, 102);
        public static readonly Color Ice = Color.FromArgb(226, 236, 247);
        public static readonly Color Button = Color.FromArgb(14, 40, 86);
        public static readonly Color ButtonHover = Color.FromArgb(26, 60, 118);
        public static readonly Color ButtonDown = Color.FromArgb(8, 27, 62);
        public static readonly Color Muted = Color.FromArgb(190, 206, 228);
        public static readonly Font Section = new Font("Segoe UI Semibold", 15f);
        public static readonly Font Title = new Font("Segoe UI Semibold", 34f);
        public static readonly Color Field = Color.FromArgb(7, 25, 58);
        public static readonly Color FieldText = Color.White;
        public static readonly Font Body = new Font("Segoe UI", 10.5f);
        public static readonly Font Small = new Font("Segoe UI", 9f);
        public static readonly Font Label = new Font("Segoe UI", 9.5f);

        public static void Style(ComboBox box)
        {
            box.FlatStyle = FlatStyle.Flat;
            box.BackColor = Field;
            box.ForeColor = FieldText;
            box.Font = Body;
        }

        public static void Style(TextBox box)
        {
            box.BorderStyle = BorderStyle.FixedSingle;
            box.BackColor = Field;
            box.ForeColor = FieldText;
            box.Font = Body;
        }
    }

    public class PadAction
    {
        public string Id;      // name used by the input config (cross, l1, axis_left_x_minus ...)
        readonly string label;
        readonly string englishLabel;
        public string Label { get { return Loc.Lang == 1 ? englishLabel : label; } }
        public string Default; // default key name
        public int X, Y;       // marker position on the 1254x1254 pad picture
        public PadAction(string id, string label, string def, int x, int y, string englishLabel = null)
        {
            Id = id; this.label = label; this.englishLabel = englishLabel ?? label;
            Default = def; X = x; Y = y;
        }
    }

    // ------------------------------------------------------------------ the form
    public class LauncherForm : Form
    {
        const string FallbackVersion = "1.0.1";
        string PortVersion = FallbackVersion; // taken from the version resource of nhl24.exe when present
        const string DefaultTitleId = "CUSA37933";
        static readonly string[] SupportedTitleIds = { "CUSA37933", "CUSA37934" };
        readonly string baseDir;
        readonly string configPath;
        readonly string usersPath;
        readonly string inputPath;
        readonly string gamePathFile;
        readonly string gameExe;

        Image padImage;

        readonly List<PadAction> actions = new List<PadAction>();
        readonly Dictionary<string, string> bindings = new Dictionary<string, string>();
        Dictionary<string, object> config;

        // simple view
        Panel simpleView;
        GlassPanel readyPanel, quickPanel, progressPanel;
        CheckRow rowGame, rowSaves, rowGpu, rowControls;
        TextBox gameFolderBox;
        TextBox profileNameBox;
        const string DefaultProfileName = "shadPS4";
        string savedProfileName;
        ComboBox outputBox, displayModeBox, upscalerBox, langBox;
        GlassSlider sharpBar;
        TransparentLabel sharpValue, pkgReqLabel, summaryLabel, versionLabel, gameVersionLabel, statusLabel;
        CheckBox vsyncQuick;
        CheckBox stretchQuick;
        FlatButton playButton;
        FlatButton simpleBtn, advancedBtn;
        // pkg progress
        TransparentLabel progressTitle, progressFile, progressNumbers;
        ProgressBar progressBar;
        FlatButton progressCancel;
        Process pkgProcess;
        string pkgTarget;
        string pkgKind;

        // advanced view
        GlassPanel advancedView;
        PictureBox padBox;
        ListView bindList;
        Label captureLabel;
        PadAction capturing;
        ComboBox resolutionBox;
        ComboBox promptLayoutBox;
        string promptFontCheckedLayout;
        string promptFontCheckedFolder;
        ComboBox fpsCapBox;
        CheckBox ignoreFlipRateBox;
        CheckBox fullscreenBox;
        ComboBox fullscreenModeBox;
        CheckBox vsyncBox;
        CheckBox neoBox;
        CheckBox fpsOverlayBox;
        CheckBox loadingIndicatorBox;
        CheckBox diagMarkerOnlyBox;
        CheckBox diagRecordOnPlayBox;
        Process diagnosticGame;
        CheckBox stretchBox;
        CheckBox fsrBox;
        CheckBox rcasBox;
        TrackBar sharpnessBar;
        Label sharpnessLabel;
        CheckBox dlssBox;
        CheckBox anisoBox;
        CheckBox highGfxBox, ultraShadowsBox;
        ComboBox lodBiasBox;
        ComboBox dlssQualityBox;
        TrackBar dlssSharpnessBar;
        ComboBox sharpenModeBox, quickSharpenBox;
        int savedBuiltinSharpness;
        Label sharpenHintLbl;
        Label dlssSharpnessLabel;
        bool isSyncing;

        readonly bool startAdvanced;

        public LauncherForm(bool advanced)
        {
            startAdvanced = advanced;
            baseDir = AppDomain.CurrentDomain.BaseDirectory;
            configPath = Path.Combine(baseDir, "user", "config.json");
            usersPath = Path.Combine(baseDir, "user", "users.json");
            inputPath = Path.Combine(baseDir, "user", "input_config", "default.ini");
            gamePathFile = Path.Combine(baseDir, "user", "game_path.txt");
            gameExe = Path.Combine(baseDir, "nhl24.exe");

            padImage = LoadImage("ps4_pad.png");

            DefineActions();
            LoadBindings();
            LoadConfig();
            savedProfileName = ReadProfileName();
            Loc.Lang = Convert.ToInt32(LauncherValue("language", 1)); // English until another language is saved

            try
            {
                if (File.Exists(gameExe))
                {
                    var fvi = FileVersionInfo.GetVersionInfo(gameExe);
                    if (fvi.FileMajorPart + fvi.FileMinorPart + fvi.FileBuildPart > 0)
                        PortVersion = fvi.FileMajorPart + "." + fvi.FileMinorPart + "." + fvi.FileBuildPart;
                }
            }
            catch (Exception) { }
            Text = "NHL24 PC v" + PortVersion;
            ClientSize = new Size(1180, 885);
            FormBorderStyle = FormBorderStyle.FixedSingle;
            MaximizeBox = false;
            StartPosition = FormStartPosition.CenterScreen;
            BackColor = Theme.Canvas;
            KeyPreview = true;
            KeyDown += OnKeyDown;
            SetStyle(ControlStyles.OptimizedDoubleBuffer | ControlStyles.AllPaintingInWmPaint | ControlStyles.UserPaint, true);
            DoubleBuffered = true;
            try { Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch (Exception) { }

            BuildUi();
            if (startAdvanced) ShowAdvanced(); else ShowSimple();
            RefreshReadyCheck();
            RefreshBindList();
        }

        protected override void OnPaintBackground(PaintEventArgs e)
        {
            var g = e.Graphics;
            g.SmoothingMode = SmoothingMode.AntiAlias;
            using (var sky = new LinearGradientBrush(ClientRectangle, Theme.Canvas, Theme.CanvasLow, LinearGradientMode.Vertical))
                g.FillRectangle(sky, ClientRectangle);
            using (var circle = new Pen(Color.FromArgb(34, Theme.Ice), 3f))
            {
                g.DrawEllipse(circle, 700, -150, 380, 380);
                g.DrawEllipse(circle, 862, 12, 56, 56);
            }
            using (var hash = new Pen(Color.FromArgb(28, Theme.Ice), 3f))
            {
                g.DrawLine(hash, 862, 212, 862, 236);
                g.DrawLine(hash, 918, 212, 918, 236);
            }
            using (var dot = new SolidBrush(Color.FromArgb(70, Theme.Accent)))
                g.FillEllipse(dot, 881, 31, 18, 18);
            using (var blueLine = new SolidBrush(Color.FromArgb(150, 0, 48, 135)))
                g.FillRectangle(blueLine, 0, 196, ClientSize.Width, 10);
            using (var gold = new SolidBrush(Theme.Accent))
                g.FillRectangle(gold, 0, 208, ClientSize.Width, 4);
            using (var white = new SolidBrush(Color.FromArgb(200, Theme.Ice)))
                g.FillRectangle(white, 0, 214, ClientSize.Width, 2);
        }

        Image LoadImage(string name)
        {
            var path = FindFile(name);
            if (path == null) return null;
            try { return Image.FromFile(path); } catch (Exception) { return null; }
        }

        string FindFile(string name)
        {
            string[] candidates = {
                Path.Combine(baseDir, name),
                Path.Combine(baseDir, "..", name),
                Path.Combine(baseDir, "..", "..", name),
            };
            foreach (var c in candidates)
                if (File.Exists(c)) return Path.GetFullPath(c);
            return null;
        }


        // ------------------------------------------------------------------ game folder / sfo
        string GameFolder
        {
            get
            {
                if (gameFolderBox != null && gameFolderBox.Text.Trim().Length > 0) return gameFolderBox.Text.Trim();
                return DefaultGameFolder();
            }
        }

        string DefaultGameFolder()
        {
            try
            {
                if (File.Exists(gamePathFile))
                {
                    var line = File.ReadAllLines(gamePathFile)[0].Trim();
                    if (line.Length > 0) return Path.GetDirectoryName(line);
                }
            }
            catch (Exception) { }
            string[] candidates = {
                Path.Combine(baseDir, "game"),
                Path.Combine(baseDir, "..", "GAME_FILE", "uroot"),
                Path.Combine(baseDir, "..", "..", "GAME_FILE", "uroot"),
            };
            foreach (var c in candidates)
                if (File.Exists(Path.Combine(c, "eboot.bin"))) return Path.GetFullPath(c);
            return Path.Combine(baseDir, "game");
        }

        static string ReadSfoString(string sfoPath, string wantedKey)
        {
            try
            {
                var d = File.ReadAllBytes(sfoPath);
                if (d.Length < 20 || BitConverter.ToUInt32(d, 0) != 0x46535000) return null;
                uint keyTable = BitConverter.ToUInt32(d, 8), dataTable = BitConverter.ToUInt32(d, 12), count = BitConverter.ToUInt32(d, 16);
                for (int i = 0; i < count; i++)
                {
                    int e = 20 + i * 16;
                    ushort keyOff = BitConverter.ToUInt16(d, e);
                    ushort fmt = BitConverter.ToUInt16(d, e + 2);
                    uint len = BitConverter.ToUInt32(d, e + 4);
                    uint dataOff = BitConverter.ToUInt32(d, e + 12);
                    int k = (int)(keyTable + keyOff), kend = k;
                    while (kend < d.Length && d[kend] != 0) kend++;
                    var key = Encoding.ASCII.GetString(d, k, kend - k);
                    if (key != wantedKey) continue;
                    if (fmt == 0x0404) return BitConverter.ToUInt32(d, (int)(dataTable + dataOff)).ToString();
                    int s = (int)(dataTable + dataOff), send = s;
                    while (send < s + len && send < d.Length && d[send] != 0) send++;
                    return Encoding.UTF8.GetString(d, s, send - s);
                }
            }
            catch (Exception) { }
            return null;
        }

        string InstalledVersion(string folder)
        {
            if (!File.Exists(Path.Combine(folder, "eboot.bin"))) return null;
            return ReadSfoString(Path.Combine(folder, "sce_sys", "param.sfo"), "APP_VER") ?? "?";
        }

        string InstalledTitleId(string folder)
        {
            if (!File.Exists(Path.Combine(folder, "eboot.bin"))) return null;
            return ReadSfoString(Path.Combine(folder, "sce_sys", "param.sfo"), "TITLE_ID");
        }

        static bool IsSupportedTitleId(string titleId)
        {
            return Array.IndexOf(SupportedTitleIds, titleId) >= 0;
        }

        // ------------------------------------------------------------------ ready check
        void RefreshReadyCheck()
        {
            var folder = GameFolder;
            var version = InstalledVersion(folder);
            var titleId = InstalledTitleId(folder);
            if (version != null)
            {
                var text = Loc.F("game_ok", version, folder);
                var upd = InstalledVersion(folder + "-UPDATE");
                if (upd != null) text += Loc.F("game_upd", upd);
                rowGame.Text = text; rowGame.Ok = true;
                gameVersionLabel.Text = Loc.F("game_line", titleId ?? DefaultTitleId, upd ?? version);
            }
            else
            {
                rowGame.Text = Loc.T("game_missing"); rowGame.Ok = false;
                gameVersionLabel.Text = Loc.T("game_line_none");
            }
            rowGame.Invalidate();

            int profiles = 0;
            var saveTitleId = titleId ?? DefaultTitleId;
            var savesDir = Path.Combine(baseDir, "user", "home", "1000", "savedata", saveTitleId);
            try { if (Directory.Exists(savesDir)) profiles = Directory.GetDirectories(savesDir).Length; } catch (Exception) { }
            var shortSaves = Path.Combine("user", "home", "1000", "savedata", saveTitleId);
            if (profiles > 0) { rowSaves.Text = Loc.F("saves_ok", profiles, shortSaves); rowSaves.Ok = true; }
            else { rowSaves.Text = Loc.F("saves_none", shortSaves); rowSaves.Ok = false; }
            rowSaves.Invalidate();

            var gpu = DetectGpu();
            if (gpu != null) { rowGpu.Text = Loc.F("gpu", gpu); rowGpu.Ok = true; }
            else { rowGpu.Text = Loc.T("gpu_unknown"); rowGpu.Ok = false; }
            rowGpu.Invalidate();

            bool custom = false;
            foreach (var a in actions) if (bindings[a.Id] != a.Default) custom = true;
            rowControls.Text = Loc.T(custom ? "controls_custom" : "controls_default"); rowControls.Ok = true;
            rowControls.Invalidate();

            pkgReqLabel.Text = Loc.F("pkg_req", Path.GetFileName(folder.TrimEnd('\\', '/')));
            RefreshSummary();
        }

        static string DetectGpu()
        {
            try
            {
                using (var searcher = new ManagementObjectSearcher("SELECT Name, AdapterRAM, PNPDeviceID FROM Win32_VideoController"))
                {
                    string best = null; long bestRam = -1;
                    foreach (ManagementObject mo in searcher.Get())
                    {
                        var name = Convert.ToString(mo["Name"]);
                        long ram = 0;
                        try { ram = Convert.ToInt64(mo["AdapterRAM"]); } catch (Exception) { }
                        long qw = RegistryVram(name);
                        if (qw > 0) ram = qw;
                        if (ram > bestRam) { bestRam = ram; best = name; }
                    }
                    if (best == null) return null;
                    return bestRam > 0 ? best + ", " + (bestRam / (1024 * 1024)) + " MiB" : best;
                }
            }
            catch (Exception) { return null; }
        }

        // AdapterRAM is a 32-bit value; the display class registry keeps the real size.
        static long RegistryVram(string name)
        {
            try
            {
                using (var cls = Microsoft.Win32.Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"))
                {
                    if (cls == null) return 0;
                    foreach (var sub in cls.GetSubKeyNames())
                    {
                        using (var k = cls.OpenSubKey(sub))
                        {
                            if (k == null) continue;
                            var desc = Convert.ToString(k.GetValue("DriverDesc"));
                            if (desc != name) continue;
                            var v = k.GetValue("HardwareInformation.qwMemorySize");
                            if (v != null) return Convert.ToInt64(v);
                        }
                    }
                }
            }
            catch (Exception) { }
            return 0;
        }

        // ------------------------------------------------------------------ actions / bindings (ini)
        void DefineActions()
        {
            // Marker coordinates refer to the 1254x1254 ps4_pad.png.
            actions.Add(new PadAction("cross", "Kríž (X)", "n", 1030, 551, "Cross (X)"));
            actions.Add(new PadAction("circle", "Kruh (O)", "b", 1120, 457, "Circle (O)"));
            actions.Add(new PadAction("square", "Štvorec", "v", 936, 457, "Square"));
            actions.Add(new PadAction("triangle", "Trojuholník", "c", 1030, 367, "Triangle"));
            actions.Add(new PadAction("l1", "L1", "q", 237, 251));
            actions.Add(new PadAction("r1", "R1", "u", 1012, 251));
            actions.Add(new PadAction("l2", "L2", "e", 237, 205));
            actions.Add(new PadAction("r2", "R2", "o", 1012, 205));
            actions.Add(new PadAction("l3", "L3 (stlačenie ľavej páčky)", "x", 421, 627, "L3 (press left stick)"));
            actions.Add(new PadAction("r3", "R3 (stlačenie pravej páčky)", "m", 833, 627, "R3 (press right stick)"));
            actions.Add(new PadAction("options", "OPTIONS", "enter", 882, 331));
            actions.Add(new PadAction("back", "SHARE", "backspace", 372, 331));
            actions.Add(new PadAction("touchpad_center", "Touchpad", "space", 627, 394));
            actions.Add(new PadAction("pad_up", "D-pad hore", "up", 228, 331, "D-pad up"));
            actions.Add(new PadAction("pad_down", "D-pad dole", "down", 228, 582, "D-pad down"));
            actions.Add(new PadAction("pad_left", "D-pad vľavo", "left", 103, 457, "D-pad left"));
            actions.Add(new PadAction("pad_right", "D-pad vpravo", "right", 354, 457, "D-pad right"));
            actions.Add(new PadAction("axis_left_y_minus", "Ľavá páčka hore", "w", 421, 560, "Left stick up"));
            actions.Add(new PadAction("axis_left_y_plus", "Ľavá páčka dole", "s", 421, 694, "Left stick down"));
            actions.Add(new PadAction("axis_left_x_minus", "Ľavá páčka vľavo", "a", 354, 627, "Left stick left"));
            actions.Add(new PadAction("axis_left_x_plus", "Ľavá páčka vpravo", "d", 488, 627, "Left stick right"));
            actions.Add(new PadAction("axis_right_y_minus", "Pravá páčka hore", "i", 833, 560, "Right stick up"));
            actions.Add(new PadAction("axis_right_y_plus", "Pravá páčka dole", "k", 833, 694, "Right stick down"));
            actions.Add(new PadAction("axis_right_x_minus", "Pravá páčka vľavo", "j", 766, 627, "Right stick left"));
            actions.Add(new PadAction("axis_right_x_plus", "Pravá páčka vpravo", "l", 900, 627, "Right stick right"));
        }

        void LoadBindings()
        {
            foreach (var a in actions) bindings[a.Id] = a.Default;
            if (!File.Exists(inputPath)) return;
            bool keyboardSection = false;
            foreach (var raw in File.ReadAllLines(inputPath))
            {
                var line = raw.Trim();
                if (line.StartsWith("# Keyboard bindings")) { keyboardSection = true; continue; }
                if (line.StartsWith("# Controller bindings")) { keyboardSection = false; continue; }
                if (!keyboardSection || line.Length == 0 || line.StartsWith("#")) continue;
                var eq = line.IndexOf('=');
                if (eq < 0) continue;
                var key = line.Substring(0, eq).Trim();
                var value = line.Substring(eq + 1).Trim();
                if (bindings.ContainsKey(key)) bindings[key] = value; // the last one wins
            }
        }

        void SaveBindings()
        {
            var sb = new StringBuilder();
            sb.AppendLine("# NHL24 PC – ovládanie (generované launcherom)");
            sb.AppendLine();
            sb.AppendLine("# Keyboard bindings");
            sb.AppendLine();
            foreach (var a in actions)
                sb.AppendLine(a.Id + " = " + bindings[a.Id]);
            sb.AppendLine();
            sb.AppendLine("# Controller bindings");
            sb.AppendLine();
            string[] pad = { "triangle", "cross", "square", "circle", "l1", "l2", "l3", "r1", "r2", "r3",
                             "options", "pad_up", "pad_down", "pad_left", "pad_right",
                             "axis_left_x", "axis_left_y", "axis_right_x", "axis_right_y" };
            foreach (var p in pad) sb.AppendLine(p + " = " + p);
            sb.AppendLine("touchpad_center = back");
            sb.AppendLine();
            sb.AppendLine("# Range of deadzones: 1 (almost none) to 127 (max)");
            sb.AppendLine("analog_deadzone = leftjoystick, 5, 127");
            sb.AppendLine("analog_deadzone = rightjoystick, 5, 127");
            sb.AppendLine();
            sb.AppendLine("override_controller_color = false, 0, 0, 255");
            Directory.CreateDirectory(Path.GetDirectoryName(inputPath));
            File.WriteAllText(inputPath, sb.ToString(), new UTF8Encoding(false));
        }

        // ------------------------------------------------------------------ config.json
        void LoadConfig()
        {
            config = null;
            if (File.Exists(configPath))
            {
                try
                {
                    var ser = new JavaScriptSerializer();
                    config = ser.Deserialize<Dictionary<string, object>>(File.ReadAllText(configPath));
                }
                catch (Exception) { config = null; }
            }
            if (config == null) config = new Dictionary<string, object>();
            if (!config.ContainsKey("GPU") || !(config["GPU"] is Dictionary<string, object>))
                config["GPU"] = new Dictionary<string, object>();
            if (!config.ContainsKey("Launcher") || !(config["Launcher"] is Dictionary<string, object>))
                config["Launcher"] = new Dictionary<string, object>();
            if (!config.ContainsKey("General") || !(config["General"] is Dictionary<string, object>))
                config["General"] = new Dictionary<string, object>();
        }

        Dictionary<string, object> Gpu { get { return (Dictionary<string, object>)config["GPU"]; } }
        Dictionary<string, object> Launcher { get { return (Dictionary<string, object>)config["Launcher"]; } }
        Dictionary<string, object> General { get { return (Dictionary<string, object>)config["General"]; } }

        object GpuValue(string key, object fallback)
        {
            object v;
            return Gpu.TryGetValue(key, out v) ? v : fallback;
        }

        // ReShade mode: the built-in sharpness is 0 and both sliders are locked; the value picked before is
        // kept in savedBuiltinSharpness and restored when the built-in mode is chosen again.
        void EnforceSharpenMode()
        {
            if (sharpenModeBox == null || dlssSharpnessBar == null || sharpenModeBox.SelectedIndex != 1) return;
            dlssSharpnessBar.Enabled = false;
            if (dlssSharpnessBar.Value != 0) dlssSharpnessBar.Value = 0;
            if (sharpBar != null && upscalerBox != null && upscalerBox.SelectedIndex >= 3)
            {
                sharpBar.Enabled = false;
                if (sharpBar.Value != 0) sharpBar.Value = 0;
            }
        }

        object LauncherValue(string key, object fallback)
        {
            object v;
            return Launcher.TryGetValue(key, out v) ? v : fallback;
        }

        // General section of the emulator: only neo_mode is edited (an old redzone_patches key is dropped), the other keys are kept as they are
        object GeneralValue(string key, object fallback)
        {
            object v;
            return General.TryGetValue(key, out v) ? v : fallback;
        }

        static bool ToBool(object value, bool fallback)
        {
            if (value == null) return fallback;
            if (value is bool) return (bool)value;
            bool b;
            if (bool.TryParse(Convert.ToString(value), out b)) return b;
            return fallback;
        }

        static Dictionary<string, object> GetPrimaryProfile(Dictionary<string, object> document)
        {
            var users = (Dictionary<string, object>)document["Users"];
            foreach (Dictionary<string, object> profile in (IList)users["user"])
            {
                object index;
                if (profile.TryGetValue("player_index", out index) && Convert.ToInt32(index) == 1)
                    return profile;
            }
            throw new InvalidDataException("No local profile is assigned to player 1.");
        }

        string ReadProfileName()
        {
            if (File.Exists(usersPath))
            {
                try
                {
                    var serializer = new JavaScriptSerializer();
                    var document = serializer.Deserialize<Dictionary<string, object>>(File.ReadAllText(usersPath));
                    return Convert.ToString(GetPrimaryProfile(document)["user_name"]);
                }
                catch (Exception) { }
            }
            return DefaultProfileName;
        }

        void SaveProfileName()
        {
            string name = profileNameBox.Text.Trim();
            if (name == savedProfileName) return;

            var encoding = new UTF8Encoding(false, true);
            if (name.Length == 0 || encoding.GetByteCount(name) > 16 || Array.Exists(name.ToCharArray(), char.IsControl))
                throw new InvalidDataException(Loc.T("profile_name_invalid"));

            var serializer = new JavaScriptSerializer();
            bool exists = File.Exists(usersPath);
            Dictionary<string, object> document;
            if (exists)
            {
                document = serializer.Deserialize<Dictionary<string, object>>(File.ReadAllText(usersPath));
            }
            else
            {
                var profiles = new Dictionary<string, object>[4];
                for (int i = 0; i < profiles.Length; i++)
                {
                    profiles[i] = new Dictionary<string, object> {
                        { "user_id", 1000 + i }, { "player_index", i + 1 }, { "user_color", i + 1 },
                        { "user_name", i == 0 ? DefaultProfileName : DefaultProfileName + "-" + (i + 1) }
                    };
                }
                document = new Dictionary<string, object> {
                    { "Users", new Dictionary<string, object> { { "user", profiles } } }
                };
            }
            GetPrimaryProfile(document)["user_name"] = name;

            Directory.CreateDirectory(Path.GetDirectoryName(usersPath));
            string temporaryPath = usersPath + "." + Guid.NewGuid().ToString("N") + ".tmp";
            try
            {
                File.WriteAllText(temporaryPath, PrettyJson(serializer.Serialize(document)), encoding);
                if (exists) File.Replace(temporaryPath, usersPath, null);
                else File.Move(temporaryPath, usersPath);
            }
            finally
            {
                File.Delete(temporaryPath);
            }
            savedProfileName = name;
        }

        void SaveConfig()
        {
            SaveProfileName();
            // the simple view and the advanced tab edit the same values; the one shown last wins
            var parts = resolutionBox.Text.Split('x');
            int w = 1280, h = 720;
            if (parts.Length == 2) { int.TryParse(parts[0].Trim(), out w); int.TryParse(parts[1].Trim(), out h); }
            w = Math.Max(640, Math.Min(7680, w));
            h = Math.Max(360, Math.Min(4320, h));
            Gpu["window_width"] = w;
            Gpu["window_height"] = h;
            // The game renders at its native 1920x1080; the emulator reports a 1080p screen so
            // the game lays out its frame correctly, and scales the output to the window (FSR).
            Gpu["internal_screen_width"] = 1920;
            Gpu["internal_screen_height"] = 1080;
            Gpu["full_screen"] = fullscreenBox.Checked;
            Gpu["full_screen_mode"] = fullscreenModeBox.SelectedIndex == 1 ? "Fullscreen" : "Windowed";
            Gpu["present_mode"] = vsyncBox.Checked ? "Fifo" : "Mailbox";
            Gpu["fsr_enabled"] = fsrBox.Checked;
            Gpu["rcas_enabled"] = rcasBox.Checked;
            Gpu["rcas_attenuation"] = sharpnessBar.Value;
            Gpu["dlss_enabled"] = dlssBox.Checked;
            int dlssQualityVal = 1;
            switch (dlssQualityBox.SelectedIndex)
            {
                case 0: dlssQualityVal = 1; break; // Quality
                case 1: dlssQualityVal = 2; break; // Balanced
                case 2: dlssQualityVal = 3; break; // Performance
                case 3: dlssQualityVal = 4; break; // UltraPerformance
                case 4: dlssQualityVal = 0; break; // DLAA
            }
            Gpu["dlss_quality"] = dlssQualityVal;
            Gpu["dlss_sharpness"] = sharpenModeBox.SelectedIndex == 1 ? 0 : dlssSharpnessBar.Value;
            Gpu["stretch_to_fill"] = stretchBox != null ? stretchBox.Checked : Convert.ToBoolean(GpuValue("stretch_to_fill", false));
            Gpu["anisotropic_filtering"] = (anisoBox != null ? anisoBox.Checked : Convert.ToInt32(LauncherValue("anisotropic_filtering", 16)) > 0) ? 16 : 0;
            Launcher["anisotropic_filtering"] = (anisoBox != null ? anisoBox.Checked : Convert.ToInt32(LauncherValue("anisotropic_filtering", 16)) > 0) ? 16 : 0;
            float lodVal = 0.0f;
            int chosenLodIdx = lodBiasBox != null ? lodBiasBox.SelectedIndex : 1;
            if (chosenLodIdx == 1) lodVal = -0.10f;
            else if (chosenLodIdx == 2) lodVal = -0.25f;
            else lodVal = 0.0f;
            Gpu["mip_lod_bias"] = lodVal;
            Launcher["mip_lod_bias"] = lodVal;
            Launcher["high_graphics"] = highGfxBox != null ? highGfxBox.Checked : Convert.ToBoolean(LauncherValue("high_graphics", true));
            Launcher["ultra_shadows"] = ultraShadowsBox != null ? ultraShadowsBox.Checked : Convert.ToBoolean(LauncherValue("ultra_shadows", false));
            int fpsCap = 60;
            if (fpsCapBox == null || !int.TryParse(fpsCapBox.Text.Trim(), out fpsCap)) fpsCap = Convert.ToInt32(GpuValue("vblank_frequency", 60));
            Gpu["vblank_frequency"] = Math.Max(30, Math.Min(240, fpsCap));
            if (ignoreFlipRateBox != null) Gpu["ignore_flip_rate"] = ignoreFlipRateBox.Checked;
            Launcher["language"] = Loc.Lang;
            if (promptLayoutBox != null)
                Launcher["prompt_layout"] = promptLayoutBox.SelectedIndex == 1 ? "xbox" :
                    promptLayoutBox.SelectedIndex == 2 ? "nintendo" : "playstation";
            Launcher["show_fps"] = fpsOverlayBox != null && fpsOverlayBox.Checked;
            Launcher["show_loading_indicator"] = loadingIndicatorBox == null || loadingIndicatorBox.Checked;
            Launcher["diag_marker_only"] = diagMarkerOnlyBox.Checked;
            Launcher["diag_record_on_play"] = diagRecordOnPlayBox.Checked;
            // Sharpening source: 0 = built-in RCAS pass (ReShade disabled for the game), 1 = ReShade
            // (the built-in sharpness is written as 0 so the two never stack; the slider value is kept).
            Launcher["sharpen_mode"] = sharpenModeBox.SelectedIndex;
            Launcher["builtin_sharpness"] = savedBuiltinSharpness;
            // Red-zone protection (src/core/cpu_patches.cpp) is always on in the emulator now; a value saved by
            // older launchers is dropped.
            General.Remove("redzone_patches");
            General["neo_mode"] = neoBox != null ? neoBox.Checked : ToBool(GeneralValue("neo_mode", true), true);
            var ser = new JavaScriptSerializer();
            Directory.CreateDirectory(Path.GetDirectoryName(configPath));
            File.WriteAllText(configPath, PrettyJson(ser.Serialize(config)), new UTF8Encoding(false));

            // game folder: only a folder other than the default lookup needs user\game_path.txt
            var folder = gameFolderBox.Text.Trim();
            bool isDefault = folder.Length == 0;
            string[] defaults = { Path.Combine(baseDir, "game"), Path.Combine(baseDir, "..", "GAME_FILE", "uroot"), Path.Combine(baseDir, "..", "..", "GAME_FILE", "uroot") };
            foreach (var d in defaults)
                if (!isDefault && string.Equals(Path.GetFullPath(folder), Path.GetFullPath(d), StringComparison.OrdinalIgnoreCase)) isDefault = true;
            if (isDefault)
            {
                if (File.Exists(gamePathFile)) File.Delete(gamePathFile);
            }
            else
            {
                Directory.CreateDirectory(Path.GetDirectoryName(gamePathFile));
                File.WriteAllText(gamePathFile, Path.Combine(folder, "eboot.bin") + "\r\n", new UTF8Encoding(false));
            }
        }

        // JavaScriptSerializer writes one line; indent it so the file stays readable.
        static string PrettyJson(string json)
        {
            var sb = new StringBuilder();
            int indent = 0;
            bool inString = false;
            for (int i = 0; i < json.Length; i++)
            {
                char c = json[i];
                if (c == '"' && (i == 0 || json[i - 1] != '\\')) inString = !inString;
                if (inString) { sb.Append(c); continue; }
                switch (c)
                {
                    case '{':
                    case '[':
                        sb.Append(c); sb.AppendLine(); indent++; sb.Append(new string(' ', indent * 2)); break;
                    case '}':
                    case ']':
                        sb.AppendLine(); indent--; sb.Append(new string(' ', indent * 2)); sb.Append(c); break;
                    case ',':
                        sb.Append(c); sb.AppendLine(); sb.Append(new string(' ', indent * 2)); break;
                    case ':':
                        sb.Append(": "); break;
                    default:
                        sb.Append(c); break;
                }
            }
            return sb.ToString();
        }

        // ------------------------------------------------------------------ UI
        void BuildUi()
        {
            SuspendLayout();

            Controls.Add(new TransparentLabel { Left = 44, Top = 46, Width = 580, Height = 70, Font = Theme.Title, Text = "NHL 24 PC" });
            versionLabel = new TransparentLabel { Left = 46, Top = 122, Width = 400, Height = 22, Font = Theme.Body, ForeColor = Theme.Muted, Text = Loc.F("version_line", PortVersion) };
            gameVersionLabel = new TransparentLabel { Left = 46, Top = 148, Width = 500, Height = 22, Font = Theme.Body, ForeColor = Theme.Muted };
            Controls.Add(versionLabel);
            Controls.Add(gameVersionLabel);

            // view switch
            simpleBtn = new FlatButton { Left = 962, Top = 30, Width = 100, Height = 34, Text = Loc.T("simple") };
            advancedBtn = new FlatButton { Left = 1062, Top = 30, Width = 100, Height = 34, Text = Loc.T("advanced") };
            simpleBtn.Click += delegate { ShowSimple(); };
            advancedBtn.Click += delegate { ShowAdvanced(); };
            Controls.Add(simpleBtn);
            Controls.Add(advancedBtn);

            BuildSimpleView();
            BuildAdvancedView();
            BuildBottomBar();
            BuildProgressPanel();

            ResumeLayout();
        }

        void BuildSimpleView()
        {
            simpleView = new Panel { Left = 0, Top = 236, Width = 1180, Height = 520, BackColor = Color.Transparent };
            Controls.Add(simpleView);

            // ---- ready check
            readyPanel = new GlassPanel { Left = 30, Top = 0, Width = 440, Height = 515 };
            simpleView.Controls.Add(readyPanel);
            readyPanel.Controls.Add(new SectionTitle { Left = 16, Top = 18, Width = 400, Text = Loc.T("ready") });
            rowGame = new CheckRow { Left = 24, Top = 84, Width = 396, Font = Theme.Body };
            rowSaves = new CheckRow { Left = 24, Top = 140, Width = 396, Font = Theme.Body };
            rowGpu = new CheckRow { Left = 24, Top = 196, Width = 396, Font = Theme.Body };
            rowControls = new CheckRow { Left = 24, Top = 252, Width = 396, Font = Theme.Body };
            readyPanel.Controls.Add(rowGame); readyPanel.Controls.Add(rowSaves);
            readyPanel.Controls.Add(rowGpu); readyPanel.Controls.Add(rowControls);
            var openBtn = new FlatButton { Left = 28, Top = 318, Width = 160, Height = 36, Text = Loc.T("open_folder") };
            openBtn.Click += delegate { OpenFolder(); };
            readyPanel.Controls.Add(openBtn);
            readyPanel.Controls.Add(new TransparentLabel { Left = 28, Top = 380, Width = 390, Height = 60, Font = Theme.Small, ForeColor = Color.FromArgb(200, 210, 225), Text = Loc.T("hint") });
            readyPanel.Controls.Add(new TransparentLabel { Left = 28, Top = 443, Width = 380, Height = 20, Font = Theme.Label, Text = Loc.T("profile_name") });
            profileNameBox = new TextBox { Left = 28, Top = 465, Width = 285, MaxLength = 16,
                Text = savedProfileName, AccessibleName = Loc.T("profile_name") };
            Theme.Style(profileNameBox);
            readyPanel.Controls.Add(profileNameBox);

            // ---- quick settings
            quickPanel = new GlassPanel { Left = 490, Top = 0, Width = 660, Height = 515 };
            simpleView.Controls.Add(quickPanel);
            quickPanel.Controls.Add(new SectionTitle { Left = 16, Top = 18, Width = 600, Text = Loc.T("quick") });

            int y = 82;
            quickPanel.Controls.Add(new TransparentLabel { Left = 28, Top = y, Width = 300, Height = 20, Font = Theme.Label, Text = Loc.T("game_folder") });
            y += 22;
            gameFolderBox = new TextBox { Left = 28, Top = y, Width = 480, Height = 30 };
            Theme.Style(gameFolderBox);
            gameFolderBox.Text = DefaultGameFolder();
            gameFolderBox.TextChanged += delegate { RefreshReadyCheck(); };
            quickPanel.Controls.Add(gameFolderBox);
            var browseBtn = new FlatButton { Left = 518, Top = y - 2, Width = 112, Height = 32, Text = Loc.T("browse") };
            browseBtn.Click += delegate { BrowseGameFolder(); };
            quickPanel.Controls.Add(browseBtn);
            y += 40;
            var installBtn = new FlatButton { Left = 28, Top = y, Width = 170, Height = 34, Text = Loc.T("install_pkg") };
            installBtn.Click += delegate { InstallPkg(); };
            quickPanel.Controls.Add(installBtn);
            pkgReqLabel = new TransparentLabel { Left = 208, Top = y - 2, Width = 430, Height = 40, Font = Theme.Small, ForeColor = Color.FromArgb(200, 210, 225) };
            quickPanel.Controls.Add(pkgReqLabel);
            y += 52;

            // two columns
            int c1 = 28, c2 = 344, cw = 290;
            quickPanel.Controls.Add(new TransparentLabel { Left = c1, Top = y, Width = cw, Height = 20, Font = Theme.Label, Text = Loc.T("output") });
            quickPanel.Controls.Add(new TransparentLabel { Left = c2, Top = y, Width = cw, Height = 20, Font = Theme.Label, Text = Loc.T("display_mode") });
            y += 22;
            outputBox = new ComboBox { Left = c1, Top = y, Width = cw, DropDownStyle = ComboBoxStyle.DropDown };
            Theme.Style(outputBox);
            outputBox.Items.AddRange(new object[] { "1280 x 720", "1600 x 900", "1920 x 1080", "2560 x 1440", "3440 x 1440", "3840 x 2160" });
            outputBox.Text = GpuValue("window_width", 1280) + " x " + GpuValue("window_height", 720);
            quickPanel.Controls.Add(outputBox);
            displayModeBox = new ComboBox { Left = c2, Top = y, Width = cw, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(displayModeBox);
            displayModeBox.Items.AddRange(new object[] { Loc.T("windowed"), Loc.T("borderless"), Loc.T("exclusive") });
            bool fs = Convert.ToBoolean(GpuValue("full_screen", false));
            displayModeBox.SelectedIndex = !fs ? 0 : (Convert.ToString(GpuValue("full_screen_mode", "Windowed")) == "Fullscreen" ? 2 : 1);
            quickPanel.Controls.Add(displayModeBox);
            y += 44;
            quickPanel.Controls.Add(new TransparentLabel { Left = c1, Top = y, Width = cw, Height = 20, Font = Theme.Label, Text = Loc.T("upscaler") });
            quickPanel.Controls.Add(new TransparentLabel { Left = c2, Top = y, Width = cw, Height = 20, Font = Theme.Label, Text = Loc.T("sharpness") });
            y += 22;
            upscalerBox = new ComboBox { Left = c1, Top = y, Width = cw, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(upscalerBox);
            upscalerBox.Items.AddRange(new object[] {
                Loc.T("ups_off"),
                Loc.T("ups_fsr"),
                Loc.T("ups_fsr_rcas"),
                Loc.T("ups_dlss_qual"),
                Loc.T("ups_dlss_bal"),
                Loc.T("ups_dlss_perf"),
                Loc.T("ups_dlss_ultra"),
                Loc.T("ups_dlss_dlaa")
            });
            bool dlss = Convert.ToBoolean(GpuValue("dlss_enabled", false));
            int dlssQual = Convert.ToInt32(GpuValue("dlss_quality", 1));
            bool fsr = Convert.ToBoolean(GpuValue("fsr_enabled", false));
            bool rcas = Convert.ToBoolean(GpuValue("rcas_enabled", true));

            int upscalerInitIdx = 0;
            if (dlss)
            {
                if (dlssQual == 1) upscalerInitIdx = 3;
                else if (dlssQual == 2) upscalerInitIdx = 4;
                else if (dlssQual == 3) upscalerInitIdx = 5;
                else if (dlssQual == 4) upscalerInitIdx = 6;
                else if (dlssQual == 0) upscalerInitIdx = 7;
                else upscalerInitIdx = 3;
            }
            else if (fsr)
            {
                upscalerInitIdx = rcas ? 2 : 1;
            }
            upscalerBox.SelectedIndex = upscalerInitIdx;
            quickPanel.Controls.Add(upscalerBox);

            int initialSharp = dlss
                ? Math.Max(0, Math.Min(1000, Convert.ToInt32(GpuValue("dlss_sharpness", 300))))
                : Math.Max(0, Math.Min(1000, Convert.ToInt32(GpuValue("rcas_attenuation", 250))));
            sharpBar = new GlassSlider { Left = c2 - 8, Top = y + 31, Width = cw - 60, Minimum = 0, Maximum = 1000, Value = initialSharp };
            quickPanel.Controls.Add(sharpBar);
            sharpValue = new TransparentLabel { Left = c2 + cw - 60, Top = y + 36, Width = 60, Height = 20, Font = Theme.Label, Text = sharpBar.Value.ToString() };
            sharpBar.ValueChanged += delegate { sharpValue.Text = sharpBar.Value.ToString(); };
            sharpBar.Enabled = (upscalerInitIdx == 2 || upscalerInitIdx >= 3);
            quickPanel.Controls.Add(sharpValue);
            quickSharpenBox = new ComboBox { Left = c2, Top = y, Width = cw, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(quickSharpenBox);
            quickSharpenBox.Items.AddRange(new object[] { Loc.T("sharpen_builtin"), Loc.T("sharpen_reshade") });
            quickSharpenBox.SelectedIndex = Convert.ToInt32(LauncherValue("sharpen_mode", 0)) == 1 ? 1 : 0;
            quickPanel.Controls.Add(quickSharpenBox);
            quickPanel.Controls.Add(new TransparentLabel { Left = c1, Top = y + 26, Width = cw + 30, Height = 20, Font = Theme.Small, ForeColor = Color.FromArgb(160, 190, 225), Text = Loc.T("ups_support_hint") });
            y += 52;
            quickPanel.Controls.Add(new TransparentLabel { Left = c1, Top = y, Width = cw, Height = 20, Font = Theme.Label, Text = Loc.T("lang") });
            y += 22;
            langBox = new ComboBox { Left = c1, Top = y, Width = cw, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(langBox);
            langBox.Items.AddRange(new object[] { "Slovenčina", "English" });
            langBox.SelectedIndex = Loc.Lang;
            langBox.SelectedIndexChanged += delegate { if (langBox.SelectedIndex != Loc.Lang) { Loc.Lang = langBox.SelectedIndex; Relayout(); } };
            quickPanel.Controls.Add(langBox);
            vsyncQuick = new CheckBox { Left = c2, Top = y + 2, Width = cw, Height = 24, Font = Theme.Body, ForeColor = Color.White, BackColor = Color.Transparent, Text = Loc.T("vsync"),
                Checked = Convert.ToString(GpuValue("present_mode", "Mailbox")) == "Fifo" };
            quickPanel.Controls.Add(vsyncQuick);
            quickPanel.Controls.Add(new TransparentLabel { Left = c2, Top = y + 28, Width = cw, Height = 36, Font = Theme.Small, ForeColor = Color.FromArgb(200, 210, 225), Text = Loc.T("vsync_desc") });
            y += 66;
            stretchQuick = new CheckBox { Left = c1, Top = y, Width = cw + 30, Height = 24, Font = Theme.Body, ForeColor = Color.White, BackColor = Color.Transparent, Text = Loc.T("stretch_to_fill"),
                Checked = Convert.ToBoolean(GpuValue("stretch_to_fill", false)) };
            quickPanel.Controls.Add(stretchQuick);
            quickPanel.Controls.Add(new TransparentLabel { Left = c1, Top = y + 24, Width = cw + 30, Height = 36, Font = Theme.Small, ForeColor = Color.FromArgb(200, 210, 225), Text = Loc.T("stretch_to_fill_desc") });
            stretchQuick.CheckedChanged += delegate { if (stretchBox != null) stretchBox.Checked = stretchQuick.Checked; RefreshSummary(); };

            // the quick controls mirror the advanced ones
            outputBox.TextChanged += delegate { resolutionBox.Text = outputBox.Text; RefreshSummary(); };
            displayModeBox.SelectedIndexChanged += delegate
            {
                fullscreenBox.Checked = displayModeBox.SelectedIndex != 0;
                fullscreenModeBox.SelectedIndex = displayModeBox.SelectedIndex == 2 ? 1 : 0;
                RefreshSummary();
            };
            upscalerBox.SelectedIndexChanged += delegate
            {
                if (isSyncing || fsrBox == null || dlssBox == null) return;
                isSyncing = true;
                try
                {
                    int idx = upscalerBox.SelectedIndex;
                    if (idx == 0)
                    {
                        fsrBox.Checked = false;
                        rcasBox.Checked = false;
                        dlssBox.Checked = false;
                        sharpBar.Enabled = false;
                    }
                    else if (idx == 1)
                    {
                        dlssBox.Checked = false;
                        fsrBox.Checked = true;
                        rcasBox.Checked = false;
                        sharpBar.Enabled = false;
                    }
                    else if (idx == 2)
                    {
                        dlssBox.Checked = false;
                        fsrBox.Checked = true;
                        rcasBox.Checked = true;
                        sharpBar.Enabled = true;
                        sharpBar.Value = sharpnessBar.Value;
                    }
                    else
                    {
                        fsrBox.Checked = false;
                        rcasBox.Checked = false;
                        dlssBox.Checked = true;
                        sharpBar.Enabled = true;
                        int qIdx = (idx == 3) ? 0 : (idx == 4) ? 1 : (idx == 5) ? 2 : (idx == 6) ? 3 : 4;
                        dlssQualityBox.SelectedIndex = qIdx;
                        sharpBar.Value = dlssSharpnessBar.Value;
                    }
                    rcasBox.Enabled = fsrBox.Checked;
                    sharpnessBar.Enabled = fsrBox.Checked && rcasBox.Checked;
                    dlssQualityBox.Enabled = dlssBox.Checked;
                    dlssSharpnessBar.Enabled = dlssBox.Checked;
                    EnforceSharpenMode();
                    RefreshSummary();
                }
                finally
                {
                    isSyncing = false;
                }
            };

            sharpBar.ValueChanged += delegate
            {
                sharpValue.Text = sharpBar.Value.ToString();
                if (isSyncing || sharpnessBar == null || dlssSharpnessBar == null) return;
                if (upscalerBox.SelectedIndex >= 3)
                {
                    if (dlssSharpnessBar.Value != sharpBar.Value)
                        dlssSharpnessBar.Value = sharpBar.Value;
                }
                else if (upscalerBox.SelectedIndex == 2)
                {
                    if (sharpnessBar.Value != sharpBar.Value)
                        sharpnessBar.Value = sharpBar.Value;
                }
            };
            vsyncQuick.CheckedChanged += delegate { vsyncBox.Checked = vsyncQuick.Checked; RefreshSummary(); };
        }

        void BuildAdvancedView()
        {
            advancedView = new GlassPanel { Left = 30, Top = 236, Width = 1120, Height = 515, Visible = false };
            Controls.Add(advancedView);

            var tabs = new SettingsNavigation { Left = 12, Top = 12, Width = 1096, Height = 491 };
            var controlsTab = new Panel { Text = Loc.T("tab_controls"), BackColor = Theme.Surface };
            var displayTab = new Panel { Text = Loc.T("tab_display"), BackColor = Theme.Surface };
            tabs.AddPage(controlsTab);
            tabs.AddPage(displayTab);
            tabs.AddPage(BuildDiagnosticsTab());

            // ---- controls tab
            padBox = new PictureBox { Left = 10, Top = 10, Width = 440, Height = 420, SizeMode = PictureBoxSizeMode.Zoom, BackColor = Theme.Surface };
            if (padImage != null) padBox.Image = padImage;
            padBox.Paint += PadPaint;
            padBox.MouseClick += PadClick;
            controlsTab.Controls.Add(padBox);

            var hint = new Label { Left = 460, Top = 10, Width = 610, Height = 44, ForeColor = Color.FromArgb(200, 210, 225), BackColor = Color.Transparent, Font = Theme.Small, Text = Loc.T("pad_hint") };
            controlsTab.Controls.Add(hint);

            controlsTab.Controls.Add(new TransparentLabel { Left = 468, Top = 52, Width = 310, Height = 22, Text = Loc.T("col_action"), ForeColor = Theme.Muted, Font = Theme.Label });
            controlsTab.Controls.Add(new TransparentLabel { Left = 798, Top = 52, Width = 240, Height = 22, Text = Loc.T("col_key"), ForeColor = Theme.Muted, Font = Theme.Label });
            bindList = new ListView { Left = 460, Top = 76, Width = 610, Height = 291, View = View.Details,
                HeaderStyle = ColumnHeaderStyle.None, FullRowSelect = true, HideSelection = false,
                BackColor = Theme.Field, ForeColor = Color.White, BorderStyle = BorderStyle.FixedSingle, Font = Theme.Label };
            bindList.Columns.Add(Loc.T("col_action"), 330);
            bindList.Columns.Add(Loc.T("col_key"), 240);
            bindList.DoubleClick += delegate { if (bindList.SelectedItems.Count > 0) BeginCapture((PadAction)bindList.SelectedItems[0].Tag); };
            controlsTab.Controls.Add(bindList);

            captureLabel = new Label { Left = 460, Top = 374, Width = 610, Height = 24, Font = new Font("Segoe UI", 10f, FontStyle.Bold), ForeColor = Theme.Accent, BackColor = Color.Transparent, Text = "" };
            controlsTab.Controls.Add(captureLabel);

            var defaultsBtn = new FlatButton { Left = 460, Top = 400, Width = 180, Height = 30, Text = Loc.T("defaults") };
            defaultsBtn.Click += delegate { foreach (var a in actions) bindings[a.Id] = a.Default; RefreshBindList(); padBox.Invalidate(); RefreshReadyCheck(); };
            controlsTab.Controls.Add(defaultsBtn);

            controlsTab.Controls.Add(new TransparentLabel { Left = 662, Top = 405, Width = 125, Height = 22,
                Text = "Button prompts", ForeColor = Theme.Muted, Font = Theme.Label });
            promptLayoutBox = new ComboBox { Left = 790, Top = 400, Width = 280,
                DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(promptLayoutBox);
            promptLayoutBox.Items.AddRange(new object[] { "PlayStation", "Xbox", "Nintendo" });
            string promptLayout = Convert.ToString(LauncherValue("prompt_layout", "playstation"));
            promptLayoutBox.SelectedIndex = promptLayout == "xbox" ? 1 : promptLayout == "nintendo" ? 2 : 0;
            controlsTab.Controls.Add(promptLayoutBox);

            // ---- display tab (the full set; mirrors the quick settings)
            int y = 20;
            displayTab.Controls.Add(new Label { Left = 20, Top = y, Width = 300, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("resolution") });
            resolutionBox = new ComboBox { Left = 330, Top = y - 3, Width = 200, DropDownStyle = ComboBoxStyle.DropDown };
            Theme.Style(resolutionBox);
            resolutionBox.Items.AddRange(new object[] { "1280 x 720", "1600 x 900", "1920 x 1080", "2560 x 1440", "3440 x 1440", "3840 x 2160" });
            resolutionBox.Text = outputBox.Text;
            displayTab.Controls.Add(resolutionBox);
            displayTab.Controls.Add(new Label { Left = 570, Top = y, Width = 190, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("fps_cap") });
            fpsCapBox = new ComboBox { Left = 770, Top = y - 3, Width = 90, DropDownStyle = ComboBoxStyle.DropDown };
            Theme.Style(fpsCapBox);
            fpsCapBox.Items.AddRange(new object[] { "60", "90", "120", "144" });
            fpsCapBox.Text = Convert.ToString(GpuValue("vblank_frequency", 60));
            displayTab.Controls.Add(fpsCapBox);
            ignoreFlipRateBox = new CheckBox { Left = 875, Top = y - 2, Width = 200, Height = 26,
                ForeColor = Theme.FieldText, BackColor = Color.Transparent, Font = Theme.Body,
                Text = Loc.Lang == 1 ? "Smooth menus & cutscenes" : "Plynulé menu a prestrihy",
                UseMnemonic = false,
                Checked = ToBool(GpuValue("ignore_flip_rate", false), false) };
            displayTab.Controls.Add(ignoreFlipRateBox);
            y += 40;
            fullscreenBox = new CheckBox { Left = 20, Top = y, Width = 300, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("borderless").Split('(')[0].Trim(), Checked = displayModeBox.SelectedIndex != 0 };
            displayTab.Controls.Add(fullscreenBox);
            fullscreenModeBox = new ComboBox { Left = 330, Top = y - 3, Width = 210, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(fullscreenModeBox);
            fullscreenModeBox.Items.AddRange(new object[] { Loc.T("borderless"), Loc.T("exclusive") });
            fullscreenModeBox.SelectedIndex = displayModeBox.SelectedIndex == 2 ? 1 : 0;
            displayTab.Controls.Add(fullscreenModeBox);
            var toolTip = new ToolTip { AutoPopDelay = 10000, InitialDelay = 400, ReshowDelay = 200, ShowAlways = true };
            toolTip.SetToolTip(fpsCapBox, Loc.T("fps_cap_desc"));
            toolTip.SetToolTip(ignoreFlipRateBox, Loc.Lang == 1
                ? "Lets the game present on every refresh, up to the configured frame rate cap."
                : "Umožní zobraziť snímku pri každom obnovení až do nastaveného limitu FPS.");

            bool neoChecked = ToBool(GeneralValue("neo_mode", true), true);
            neoBox = new CheckBox { Left = 550, Top = y, Width = 520, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("neo_mode_label"), Checked = neoChecked };
            displayTab.Controls.Add(neoBox);
            toolTip.SetToolTip(neoBox, Loc.T("neo_mode_desc"));
            neoBox.CheckedChanged += delegate { RefreshSummary(); };

            y += 40;
            vsyncBox = new CheckBox { Left = 20, Top = y, Width = 500, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("vsync_label"), Checked = vsyncQuick.Checked };
            displayTab.Controls.Add(vsyncBox);
            toolTip.SetToolTip(vsyncBox, Loc.T("vsync_desc"));

            bool anisoChecked = Convert.ToInt32(LauncherValue("anisotropic_filtering", GpuValue("anisotropic_filtering", 16))) > 0;
            anisoBox = new CheckBox { Left = 550, Top = y, Width = 520, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("aniso_label"), Checked = anisoChecked };
            displayTab.Controls.Add(anisoBox);
            toolTip.SetToolTip(anisoBox, Loc.T("aniso_desc"));

            y += 35;
            stretchBox = new CheckBox { Left = 20, Top = y, Width = 500, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body,
                Text = Loc.T("stretch_to_fill"), Checked = Convert.ToBoolean(GpuValue("stretch_to_fill", false)) };
            displayTab.Controls.Add(stretchBox);
            toolTip.SetToolTip(stretchBox, Loc.T("stretch_to_fill_desc"));

            float advLod = Convert.ToSingle(LauncherValue("mip_lod_bias", GpuValue("mip_lod_bias", -0.10f)), System.Globalization.CultureInfo.InvariantCulture);
            int advLodIdx = (Math.Abs(advLod - 0.0f) < 0.04f) ? 0 : (advLod <= -0.20f ? 2 : 1);
            var lodLbl = new Label { Left = 550, Top = y + 3, Width = 175, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("lod_bias") };
            lodBiasBox = new ComboBox { Left = 730, Top = y, Width = 230, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(lodBiasBox);
            lodBiasBox.Items.AddRange(new object[] { Loc.T("lod_bias_0"), Loc.T("lod_bias_1"), Loc.T("lod_bias_2") });
            lodBiasBox.SelectedIndex = advLodIdx;
            displayTab.Controls.Add(lodLbl);
            displayTab.Controls.Add(lodBiasBox);
            toolTip.SetToolTip(lodBiasBox, Loc.T("lod_bias_desc"));
            toolTip.SetToolTip(lodLbl, Loc.T("lod_bias_desc"));

            y += 35;
            highGfxBox = new CheckBox { Left = 20, Top = y, Width = 500, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body,
                Text = Loc.T("high_gfx_label"), Checked = Convert.ToBoolean(LauncherValue("high_graphics", true)) };
            displayTab.Controls.Add(highGfxBox);
            toolTip.SetToolTip(highGfxBox, Loc.T("high_gfx_desc"));
            ultraShadowsBox = new CheckBox { Left = 540, Top = y, Width = 420, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body,
                Text = Loc.T("ultra_shadows_label"), Checked = Convert.ToBoolean(LauncherValue("ultra_shadows", false)) };
            displayTab.Controls.Add(ultraShadowsBox);
            toolTip.SetToolTip(ultraShadowsBox, Loc.T("ultra_shadows_desc"));
            y += 45;
            var fsrGroup = new GroupBox { Left = 20, Top = y, Width = 510, Height = 210, ForeColor = Color.White, Font = Theme.Body, Text = Loc.T("fsr_group") };
            fsrBox = new CheckBox { Left = 15, Top = 25, Width = 470, ForeColor = Color.White, Text = Loc.T("fsr_box"), Checked = Convert.ToBoolean(GpuValue("fsr_enabled", false)) };
            rcasBox = new CheckBox { Left = 15, Top = 55, Width = 470, ForeColor = Color.White, Text = Loc.T("rcas_box"), Checked = Convert.ToBoolean(GpuValue("rcas_enabled", true)) };
            rcasBox.Enabled = fsrBox.Checked;
            sharpnessBar = new TrackBar { Left = 15, Top = 90, Width = 330, Minimum = 0, Maximum = 1000, TickFrequency = 100, Value = Math.Max(0, Math.Min(1000, Convert.ToInt32(GpuValue("rcas_attenuation", 250)))), BackColor = Theme.Surface };
            sharpnessBar.Enabled = fsrBox.Checked && rcasBox.Checked;
            sharpnessLabel = new Label { Left = 355, Top = 95, Width = 140, ForeColor = Color.White };
            sharpnessBar.ValueChanged += delegate { sharpnessLabel.Text = Loc.T("sharpness") + ": " + sharpnessBar.Value; };
            sharpnessLabel.Text = Loc.T("sharpness") + ": " + sharpnessBar.Value;
            var fsrGpuLbl = new Label { Left = 15, Top = 145, Width = 480, Height = 55, ForeColor = Color.FromArgb(170, 200, 230), BackColor = Color.Transparent, Font = Theme.Small, Text = Loc.T("fsr_supported_gpus") };
            fsrGroup.Controls.Add(fsrBox); fsrGroup.Controls.Add(rcasBox); fsrGroup.Controls.Add(sharpnessBar); fsrGroup.Controls.Add(sharpnessLabel); fsrGroup.Controls.Add(fsrGpuLbl);
            displayTab.Controls.Add(fsrGroup);

            var dlssGroup = new GroupBox { Left = 550, Top = y, Width = 520, Height = 240, ForeColor = Color.White, Font = Theme.Body, Text = Loc.T("dlss_group") };
            dlssBox = new CheckBox { Left = 15, Top = 25, Width = 480, ForeColor = Color.White, Text = Loc.T("dlss_box"), Checked = Convert.ToBoolean(GpuValue("dlss_enabled", false)) };
            var dlssQualityLbl = new Label { Left = 15, Top = 58, Width = 120, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("dlss_quality") };
            dlssQualityBox = new ComboBox { Left = 140, Top = 55, Width = 260, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(dlssQualityBox);
            dlssQualityBox.Items.AddRange(new object[] {
                Loc.T("dlss_qual_item"),
                Loc.T("dlss_bal_item"),
                Loc.T("dlss_perf_item"),
                Loc.T("dlss_ultra_item"),
                Loc.T("dlss_dlaa_item")
            });
            int dlssQualInit = Convert.ToInt32(GpuValue("dlss_quality", 1));
            int qBoxIdx = 0;
            if (dlssQualInit == 0) qBoxIdx = 4;
            else if (dlssQualInit == 1) qBoxIdx = 0;
            else if (dlssQualInit == 2) qBoxIdx = 1;
            else if (dlssQualInit == 3) qBoxIdx = 2;
            else if (dlssQualInit == 4) qBoxIdx = 3;
            dlssQualityBox.SelectedIndex = qBoxIdx;
            dlssQualityBox.Enabled = dlssBox.Checked;

            dlssSharpnessBar = new TrackBar { Left = 15, Top = 128, Width = 330, Minimum = 0, Maximum = 1000, TickFrequency = 100, Value = Math.Max(0, Math.Min(1000, Convert.ToInt32(LauncherValue("builtin_sharpness", GpuValue("dlss_sharpness", 300))))), BackColor = Theme.Surface };
            savedBuiltinSharpness = dlssSharpnessBar.Value;
            dlssSharpnessBar.Enabled = dlssBox.Checked;
            dlssSharpnessLabel = new Label { Left = 355, Top = 133, Width = 150, ForeColor = Color.White };
            dlssSharpnessBar.ValueChanged += delegate
            {
                dlssSharpnessLabel.Text = Loc.T("sharpness") + ": " + dlssSharpnessBar.Value;
                if (sharpenModeBox == null || sharpenModeBox.SelectedIndex == 0) savedBuiltinSharpness = dlssSharpnessBar.Value;
            };
            dlssSharpnessLabel.Text = Loc.T("sharpness") + ": " + dlssSharpnessBar.Value;
            var sharpenModeLbl = new Label { Left = 15, Top = 93, Width = 120, ForeColor = Color.White, BackColor = Color.Transparent, Font = Theme.Body, Text = Loc.T("sharpen_mode") };
            sharpenModeBox = new ComboBox { Left = 140, Top = 90, Width = 260, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(sharpenModeBox);
            sharpenModeBox.Items.AddRange(new object[] { Loc.T("sharpen_builtin"), Loc.T("sharpen_reshade") });
            sharpenModeBox.SelectedIndex = Convert.ToInt32(LauncherValue("sharpen_mode", 0)) == 1 ? 1 : 0;
            sharpenHintLbl = new Label { Left = 405, Top = 93, Width = 105, Height = 40, ForeColor = Color.FromArgb(255, 190, 120), BackColor = Color.Transparent, Font = Theme.Small };
            Action refreshSharpenHint = delegate
            {
                sharpenHintLbl.Text = sharpenModeBox.SelectedIndex == 1 && !File.Exists(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData), "ReShade", "ReShade64.json"))
                    ? Loc.T("sharpen_reshade_missing") : "";
            };
            sharpenModeBox.SelectedIndexChanged += delegate
            {
                refreshSharpenHint();
                if (sharpenModeBox.SelectedIndex == 1) EnforceSharpenMode();
                else
                {
                    dlssSharpnessBar.Enabled = dlssBox.Checked;
                    dlssSharpnessBar.Value = savedBuiltinSharpness;
                    if (sharpBar != null && upscalerBox != null && upscalerBox.SelectedIndex >= 3) sharpBar.Enabled = true;
                }
            };
            refreshSharpenHint();
            var dlssGpuLbl = new Label { Left = 15, Top = 180, Width = 490, Height = 50, ForeColor = Color.FromArgb(170, 200, 230), BackColor = Color.Transparent, Font = Theme.Small, Text = Loc.T("dlss_supported_gpus") };

            dlssGroup.Controls.Add(dlssBox);
            dlssGroup.Controls.Add(dlssQualityLbl);
            dlssGroup.Controls.Add(dlssQualityBox);
            dlssGroup.Controls.Add(dlssSharpnessBar);
            dlssGroup.Controls.Add(dlssSharpnessLabel);
            dlssGroup.Controls.Add(sharpenModeLbl);
            dlssGroup.Controls.Add(sharpenModeBox);
            dlssGroup.Controls.Add(sharpenHintLbl);
            dlssGroup.Controls.Add(dlssGpuLbl);
            displayTab.Controls.Add(dlssGroup);

            toolTip.SetToolTip(resolutionBox, Loc.T("display_note"));

            // advanced -> quick mirroring
            resolutionBox.TextChanged += delegate { if (outputBox.Text != resolutionBox.Text) outputBox.Text = resolutionBox.Text; };
            EventHandler syncMode = delegate
            {
                int idx = !fullscreenBox.Checked ? 0 : (fullscreenModeBox.SelectedIndex == 1 ? 2 : 1);
                if (displayModeBox.SelectedIndex != idx) displayModeBox.SelectedIndex = idx;
            };
            fullscreenBox.CheckedChanged += syncMode;
            fullscreenModeBox.SelectedIndexChanged += syncMode;

            Action syncUpscalerToQuick = delegate
            {
                if (isSyncing || upscalerBox == null) return;
                isSyncing = true;
                try
                {
                    if (dlssBox.Checked)
                    {
                        int qIdx = dlssQualityBox.SelectedIndex;
                        int uIdx = (qIdx == 0) ? 3 : (qIdx == 1) ? 4 : (qIdx == 2) ? 5 : (qIdx == 3) ? 6 : 7;
                        upscalerBox.SelectedIndex = uIdx;
                        sharpBar.Enabled = true;
                        sharpBar.Value = dlssSharpnessBar.Value;
                    }
                    else if (fsrBox.Checked)
                    {
                        upscalerBox.SelectedIndex = rcasBox.Checked ? 2 : 1;
                        sharpBar.Enabled = rcasBox.Checked;
                        sharpBar.Value = sharpnessBar.Value;
                    }
                    else
                    {
                        upscalerBox.SelectedIndex = 0;
                        sharpBar.Enabled = false;
                    }
                    rcasBox.Enabled = fsrBox.Checked;
                    sharpnessBar.Enabled = fsrBox.Checked && rcasBox.Checked;
                    dlssQualityBox.Enabled = dlssBox.Checked;
                    dlssSharpnessBar.Enabled = dlssBox.Checked;
                    EnforceSharpenMode();
                    RefreshSummary();
                }
                finally
                {
                    isSyncing = false;
                }
            };

            fsrBox.CheckedChanged += delegate
            {
                if (fsrBox.Checked && dlssBox.Checked) dlssBox.Checked = false;
                syncUpscalerToQuick();
            };
            rcasBox.CheckedChanged += delegate { syncUpscalerToQuick(); };
            sharpnessBar.ValueChanged += delegate
            {
                if (!isSyncing && fsrBox.Checked && sharpBar.Value != sharpnessBar.Value)
                    sharpBar.Value = sharpnessBar.Value;
            };

            dlssBox.CheckedChanged += delegate
            {
                if (dlssBox.Checked && fsrBox.Checked) fsrBox.Checked = false;
                syncUpscalerToQuick();
            };
            dlssQualityBox.SelectedIndexChanged += delegate { syncUpscalerToQuick(); };
            // the Quick settings and Display tab sharpening choices mirror each other
            quickSharpenBox.SelectedIndexChanged += delegate { if (sharpenModeBox.SelectedIndex != quickSharpenBox.SelectedIndex) sharpenModeBox.SelectedIndex = quickSharpenBox.SelectedIndex; };
            sharpenModeBox.SelectedIndexChanged += delegate { if (quickSharpenBox.SelectedIndex != sharpenModeBox.SelectedIndex) quickSharpenBox.SelectedIndex = sharpenModeBox.SelectedIndex; };
            EnforceSharpenMode();
            dlssSharpnessBar.ValueChanged += delegate
            {
                if (!isSyncing && dlssBox.Checked && sharpBar.Value != dlssSharpnessBar.Value)
                    sharpBar.Value = dlssSharpnessBar.Value;
            };
            vsyncBox.CheckedChanged += delegate { if (vsyncQuick.Checked != vsyncBox.Checked) vsyncQuick.Checked = vsyncBox.Checked; };
            stretchBox.CheckedChanged += delegate { if (stretchQuick != null && stretchQuick.Checked != stretchBox.Checked) stretchQuick.Checked = stretchBox.Checked; RefreshSummary(); };

            AddPerformanceTab(tabs);
            advancedView.Controls.Add(tabs);
        }

        string previousPresetResolution, previousPresetFps;
        int previousPresetUpscaler;
        bool previousPresetNeo, previousPresetHadReadbacks;
        object previousPresetReadbacks;

        void AddPerformanceTab(SettingsNavigation tabs)
        {
            bool english = Loc.Lang == 1;
            var page = new Panel { Text = english ? "Performance" : "Výkon", BackColor = Theme.Surface };

            var preset = new ComboBox { Left = 20, Top = 41, Width = 235, DropDownStyle = ComboBoxStyle.DropDownList };
            Theme.Style(preset);
            preset.Items.AddRange(english
                ? new object[] { "Compatibility", "Balanced", "Quality" }
                : new object[] { "Kompatibilita", "Vyvážený", "Kvalita" });
            var preview = new Label { Left = 20, Top = 84, Width = 940, Height = 60, ForeColor = Color.White, Font = Theme.Body };
            preset.SelectedIndexChanged += delegate
            {
                preview.Text = (english ? new[] {
                    "1280 × 720 output · 60 FPS · Upscaling off · Base PS4 mode",
                    "1920 × 1080 output · 60 FPS · Upscaling off · Base PS4 mode",
                    "2560 × 1440 output · 60 FPS · FSR · PS4 Pro mode"
                } : new[] {
                    "Výstup 1280 × 720 · 60 FPS · Upscaling vypnutý · Základný režim PS4",
                    "Výstup 1920 × 1080 · 60 FPS · Upscaling vypnutý · Základný režim PS4",
                    "Výstup 2560 × 1440 · 60 FPS · FSR · Režim PS4 Pro"
                })[preset.SelectedIndex] + "\n" + (english
                    ? "GPU readbacks use Relaxed. Apply previews these settings. Save or Play keeps them."
                    : "GPU readbacks používa režim Relaxed. Použiť zobrazí nastavenia. Uložiť alebo Hrať ich zachová.");
            };
            preset.SelectedIndex = 0;

            var apply = new FlatButton { Left = 272, Top = 38, Width = 110, Height = 30, Text = english ? "Apply preset" : "Použiť profil" };
            var restore = new FlatButton { Left = 396, Top = 38, Width = 165, Height = 30,
                Text = english ? "Restore previous" : "Obnoviť predošlé", Enabled = previousPresetResolution != null };
            apply.Click += delegate
            {
                previousPresetResolution = resolutionBox.Text;
                previousPresetFps = fpsCapBox.Text;
                previousPresetUpscaler = upscalerBox.SelectedIndex;
                previousPresetNeo = neoBox.Checked;
                previousPresetHadReadbacks = Gpu.TryGetValue("readbacks_mode", out previousPresetReadbacks);
                resolutionBox.Text = new[] { "1280 x 720", "1920 x 1080", "2560 x 1440" }[preset.SelectedIndex];
                fpsCapBox.Text = "60";
                upscalerBox.SelectedIndex = preset.SelectedIndex == 2 ? 1 : 0;
                neoBox.Checked = preset.SelectedIndex == 2;
                Gpu["readbacks_mode"] = 1;
                restore.Enabled = true;
                RefreshSummary();
            };
            restore.Click += delegate
            {
                resolutionBox.Text = previousPresetResolution;
                fpsCapBox.Text = previousPresetFps;
                upscalerBox.SelectedIndex = previousPresetUpscaler;
                neoBox.Checked = previousPresetNeo;
                if (previousPresetHadReadbacks) Gpu["readbacks_mode"] = previousPresetReadbacks;
                else Gpu.Remove("readbacks_mode");
                previousPresetResolution = null;
                restore.Enabled = false;
                RefreshSummary();
            };
            page.Controls.AddRange(new Control[] {
                new Label { Left = 20, Top = 15, Width = 300, Text = english ? "Graphics presets" : "Grafické profily", ForeColor = Color.White, Font = Theme.Body },
                preset, apply, restore, preview
            });

            object section;
            var vulkan = config.TryGetValue("Vulkan", out section) ? section as Dictionary<string, object> : null;
            object enabled;
            var cacheToggle = new CheckBox { Left = 20, Top = 185, Width = 550, Height = 30, ForeColor = Color.White, Font = Theme.Body,
                Text = english ? "Keep the Vulkan driver pipeline cache between sessions" : "Zachovať cache Vulkan pipeline medzi spusteniami",
                Checked = vulkan != null && vulkan.TryGetValue("pipeline_cache_enabled", out enabled) && ToBool(enabled, false) };
            cacheToggle.CheckedChanged += delegate
            {
                if (vulkan == null) config["Vulkan"] = vulkan = new Dictionary<string, object>();
                vulkan["pipeline_cache_enabled"] = cacheToggle.Checked;
            };
            var cacheDir = Path.Combine(baseDir, "user", "cache");
            var cacheStatus = new Label { Left = 20, Top = 223, Width = 940, Height = 46, ForeColor = Color.White, Font = Theme.Small };
            Func<long, string> formatSize = bytes => bytes < 1024
                ? string.Format("{0:N0} B", bytes)
                : bytes < 1048576 ? string.Format("{0:N1} KiB", bytes / 1024.0)
                                  : string.Format("{0:N1} MiB", bytes / 1048576.0);
            Action refreshCacheStatus = delegate
            {
                var serial = InstalledTitleId(GameFolder);
                if (!IsSupportedTitleId(serial))
                {
                    cacheStatus.Text = english ? "No supported game installation selected." : "Nie je vybraná podporovaná inštalácia hry.";
                    return;
                }
                try
                {
                    var file = new FileInfo(Path.Combine(cacheDir, serial + ".vkcache"));
                    var archive = new FileInfo(Path.Combine(cacheDir, serial + ".zip"));
                    var directory = new DirectoryInfo(Path.Combine(cacheDir, serial));
                    long shaderBytes = archive.Exists ? archive.Length : 0;
                    if (directory.Exists)
                    {
                        foreach (var entry in directory.EnumerateFiles())
                            shaderBytes += entry.Length;
                    }
                    cacheStatus.Text = string.Format(
                        english ? "{0} · Vulkan driver cache: {1}\r\nShader and pipeline data: {2}"
                                : "{0} · Cache ovládača Vulkan: {1}\r\nDáta shaderov a pipeline: {2}",
                        serial, file.Exists ? formatSize(file.Length) : "—", formatSize(shaderBytes));
                }
                catch (IOException) { cacheStatus.Text = english ? "Cache is temporarily unavailable." : "Cache je dočasne nedostupná."; }
                catch (UnauthorizedAccessException) { cacheStatus.Text = english ? "Cannot read the cache folder." : "Priečinok cache sa nedá prečítať."; }
            };
            var openCache = new FlatButton { Left = 20, Top = 276, Width = 190, Height = 31, Text = english ? "Open cache folder" : "Otvoriť priečinok cache" };
            openCache.Click += delegate
            {
                try
                {
                    Directory.CreateDirectory(cacheDir);
                    Process.Start(cacheDir);
                }
                catch (Exception ex)
                {
                    MessageBox.Show(this, ex.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                }
            };
            tabs.AddPage(page, refreshCacheStatus);
            page.Controls.AddRange(new Control[] {
                new Label { Left = 20, Top = 153, Width = 300, Text = english ? "Pipeline cache" : "Cache pipeline", ForeColor = Color.White, Font = Theme.Body },
                cacheToggle, cacheStatus, openCache
            });
        }

        void BuildBottomBar()
        {
            var bar = new GlassPanel { Left = 0, Top = 770, Width = 1180, Height = 115, Radius = 1, Fill = Color.FromArgb(235, 3, 14, 36), Border = Color.FromArgb(150, Theme.Accent) };
            Controls.Add(bar);
            summaryLabel = new TransparentLabel { Left = 46, Top = 40, Width = 640, Height = 26, Font = new Font("Segoe UI", 11f, FontStyle.Bold), ForeColor = Color.FromArgb(230, 235, 245) };
            bar.Controls.Add(summaryLabel);
            statusLabel = new TransparentLabel { Left = 46, Top = 72, Width = 660, Height = 22, AutoEllipsis = true, Font = Theme.Small, ForeColor = Color.FromArgb(180, 190, 205) };
            bar.Controls.Add(statusLabel);
            var saveBtn = new FlatButton { Left = 720, Top = 40, Width = 110, Height = 36, Text = Loc.T("save") };
            saveBtn.Click += delegate { if (SaveAll()) statusLabel.Text = Loc.T("saved") + ": " + configPath; };
            bar.Controls.Add(saveBtn);
            playButton = new FlatButton { Left = 850, Top = 34, Width = 280, Height = 48, Font = Theme.Section, Text = Loc.T("play") };
            playButton.SetAccent(true);
            playButton.Click += delegate { if (SaveAll()) RunGame(); };
            bar.Controls.Add(playButton);
            statusLabel.Text = File.Exists(gameExe) ? "nhl24.exe: " + gameExe : Loc.F("no_exe", gameExe);
        }

        void BuildProgressPanel()
        {
            progressPanel = new GlassPanel { Left = 290, Top = 330, Width = 600, Height = 230, Visible = false, Fill = Color.FromArgb(245, 4, 18, 44), Border = Theme.Accent };
            Controls.Add(progressPanel);
            progressPanel.BringToFront();
            progressPanel.Controls.Add(new SectionTitle { Left = 16, Top = 14, Width = 560, Text = Loc.T("pkg_title") });
            progressTitle = new TransparentLabel { Left = 28, Top = 72, Width = 544, Height = 24, Font = Theme.Body };
            progressFile = new TransparentLabel { Left = 28, Top = 98, Width = 544, Height = 22, Font = Theme.Small, ForeColor = Color.FromArgb(200, 210, 225), AutoEllipsis = true };
            progressBar = new ProgressBar { Left = 28, Top = 126, Width = 544, Height = 22, Minimum = 0, Maximum = 1000 };
            progressNumbers = new TransparentLabel { Left = 28, Top = 154, Width = 544, Height = 22, Font = Theme.Small };
            progressCancel = new FlatButton { Left = 452, Top = 184, Width = 120, Height = 32, Text = Loc.T("cancel") };
            progressCancel.Click += delegate { CancelOrClosePkg(); };
            progressPanel.Controls.Add(progressTitle); progressPanel.Controls.Add(progressFile);
            progressPanel.Controls.Add(progressBar); progressPanel.Controls.Add(progressNumbers);
            progressPanel.Controls.Add(progressCancel);
        }

        void Relayout()
        {
            // language change: rebuild everything with the new strings
            var state = new Dictionary<string, object>();
            SaveAllSilently();
            Controls.Clear();
            BuildUi();
            ShowSimple();
            RefreshReadyCheck();
            RefreshBindList();
        }

        void ShowSimple()
        {
            simpleView.Visible = true;
            advancedView.Visible = false;
            simpleBtn.SetAccent(true);
            advancedBtn.SetAccent(false);
        }

        void ShowAdvanced()
        {
            simpleView.Visible = false;
            advancedView.Visible = true;
            simpleBtn.SetAccent(false);
            advancedBtn.SetAccent(true);
        }

        void RefreshSummary()
        {
            if (summaryLabel == null || outputBox == null) return;
            var parts = new List<string>();
            parts.Add(outputBox.Text.ToUpperInvariant());
            parts.Add(displayModeBox.SelectedIndex >= 0 ? (string)displayModeBox.Items[displayModeBox.SelectedIndex] : "");
            parts.Add(upscalerBox.SelectedIndex >= 0 ? (string)upscalerBox.Items[upscalerBox.SelectedIndex] : "");
            parts.Add(Loc.T("vsync") + (vsyncQuick.Checked ? " ✓" : " ✗"));
            parts.Add((neoBox != null ? neoBox.Checked : ToBool(GeneralValue("neo_mode", true), true)) ? "PS4 PRO" : "BASE PS4");
            if (stretchQuick != null && stretchQuick.Checked) parts.Add("21:9 FILL");
            summaryLabel.Text = string.Join("   •   ", parts.ToArray()).ToUpperInvariant();
        }

        void OpenFolder()
        {
            var folder = Directory.Exists(GameFolder) ? GameFolder : baseDir;
            try { Process.Start("explorer.exe", "\"" + folder + "\""); } catch (Exception) { }
        }

        void BrowseGameFolder()
        {
            using (var dlg = new FolderBrowserDialog { SelectedPath = Directory.Exists(GameFolder) ? GameFolder : baseDir, ShowNewFolderButton = true })
            {
                if (dlg.ShowDialog(this) == DialogResult.OK) gameFolderBox.Text = dlg.SelectedPath;
            }
        }

        // ------------------------------------------------------------------ PKG installation
        void InstallPkg()
        {
            if (!File.Exists(gameExe))
            {
                MessageBox.Show(this, Loc.F("no_exe", gameExe), "NHL24 PC", MessageBoxButtons.OK, MessageBoxIcon.Error);
                return;
            }
            string pkgFile;
            using (var dlg = new OpenFileDialog { Filter = "PS4 package (*.pkg)|*.pkg|All files (*.*)|*.*", Title = Loc.T("install_pkg") })
            {
                if (dlg.ShowDialog(this) != DialogResult.OK) return;
                pkgFile = dlg.FileName;
            }
            var folder = GameFolder;
            if (folder.Length == 0) folder = Path.Combine(baseDir, "game");
            gameFolderBox.Text = folder;
            var folderArg = folder.TrimEnd('\\');

            // phase 1: package information only (nothing is written yet)
            string info = RunPkgInfo(pkgFile, folderArg);
            if (info == null) return;
            string infoLine = null, target = folderArg;
            foreach (var line in info.Split('\n'))
            {
                var l = line.Trim();
                if (l.StartsWith("pkg: ")) infoLine = l;
                else if (l.StartsWith("target: ")) target = l.Substring(8).Trim();
                else if (l.StartsWith("error: "))
                {
                    MessageBox.Show(this, Loc.F("pkg_error", l.Substring(7)), Loc.T("pkg_title"), MessageBoxButtons.OK, MessageBoxIcon.Error);
                    return;
                }
            }
            if (infoLine == null)
            {
                MessageBox.Show(this, Loc.F("pkg_error", info.Trim()), Loc.T("pkg_title"), MessageBoxButtons.OK, MessageBoxIcon.Error);
                return;
            }
            var titleId = Field(infoLine, "title_id");
            var kind = Field(infoLine, "kind");
            var ver = Field(infoLine, "app_ver");
            var title = Field(infoLine, "title");
            long size = 0;
            long.TryParse(Field(infoLine, "size"), out size);
            if (!IsSupportedTitleId(titleId) || (kind != "base" && kind != "patch"))
            {
                MessageBox.Show(this, Loc.F("pkg_wrong", titleId, title.Length > 0 ? title : Loc.T("pkg_kind_other")), Loc.T("pkg_title"), MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }
            var kindText = kind == "base" ? Loc.T("pkg_kind_base") : Loc.T("pkg_kind_patch");
            if (MessageBox.Show(this, Loc.F("pkg_confirm", kindText, title, ver, size / (1024 * 1024), target), Loc.T("pkg_title"),
                    MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes)
                return;

            // phase 2: extraction with progress
            pkgTarget = target;
            pkgKind = kind;
            progressTitle.Text = kindText + ": " + title + " v" + ver;
            progressFile.Text = Path.GetFileName(pkgFile);
            progressNumbers.Text = "";
            progressBar.Value = 0;
            progressCancel.Text = Loc.T("cancel");
            progressPanel.Visible = true;
            progressPanel.BringToFront();

            var psi = new ProcessStartInfo(gameExe)
            {
                Arguments = "--extract-pkg \"" + pkgFile + "\" --extract-to \"" + folderArg + "\"",
                WorkingDirectory = baseDir,
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                CreateNoWindow = true,
                StandardOutputEncoding = Encoding.UTF8,
            };
            try
            {
                pkgProcess = new Process { StartInfo = psi, EnableRaisingEvents = true };
                pkgProcess.OutputDataReceived += (s, e) => { if (e.Data != null) BeginInvoke(new Action<string>(OnPkgLine), e.Data); };
                pkgProcess.Exited += (s, e) => { BeginInvoke(new Action(OnPkgExited)); };
                pkgProcess.Start();
                pkgProcess.BeginOutputReadLine();
                pkgProcess.BeginErrorReadLine();
            }
            catch (Exception ex)
            {
                pkgProcess = null;
                progressTitle.Text = Loc.F("pkg_error", ex.Message);
                progressCancel.Text = Loc.T("close");
            }
        }

        // "nhl24.exe --extract-pkg <file> --extract-to <folder> --pkg-info": header + param.sfo only
        string RunPkgInfo(string pkgFile, string folderArg)
        {
            var psi = new ProcessStartInfo(gameExe)
            {
                Arguments = "--extract-pkg \"" + pkgFile + "\" --extract-to \"" + folderArg + "\" --pkg-info",
                WorkingDirectory = baseDir,
                UseShellExecute = false,
                RedirectStandardOutput = true,
                CreateNoWindow = true,
                StandardOutputEncoding = Encoding.UTF8,
            };
            try
            {
                Cursor = Cursors.WaitCursor;
                using (var proc = Process.Start(psi))
                {
                    var output = proc.StandardOutput.ReadToEnd();
                    if (!proc.WaitForExit(60000)) { try { proc.Kill(); } catch (Exception) { } }
                    return output;
                }
            }
            catch (Exception ex)
            {
                MessageBox.Show(this, Loc.F("pkg_error", ex.Message), Loc.T("pkg_title"), MessageBoxButtons.OK, MessageBoxIcon.Error);
                return null;
            }
            finally { Cursor = Cursors.Default; }
        }

        static string Field(string line, string key)
        {
            // key=value or key="value" inside the "pkg:" line
            var idx = line.IndexOf(" " + key + "=", StringComparison.Ordinal);
            if (idx < 0) return "";
            idx += key.Length + 2;
            if (idx < line.Length && line[idx] == '"')
            {
                var end = line.IndexOf('"', idx + 1);
                return end < 0 ? line.Substring(idx + 1) : line.Substring(idx + 1, end - idx - 1);
            }
            var sp = line.IndexOf(' ', idx);
            return sp < 0 ? line.Substring(idx) : line.Substring(idx, sp - idx);
        }

        void OnPkgLine(string line)
        {
            if (line.StartsWith("pkg: "))
            {
                pkgKind = Field(line, "kind");
            }
            else if (line.StartsWith("target: "))
            {
                pkgTarget = line.Substring(8).Trim();
                progressFile.Text = pkgTarget;
            }
            else if (line.StartsWith("progress "))
            {
                var p = line.Split(new[] { ' ' }, 6);
                if (p.Length < 6) return;
                long filesDone, filesTotal, bytesDone, bytesTotal;
                long.TryParse(p[1], out filesDone); long.TryParse(p[2], out filesTotal);
                long.TryParse(p[3], out bytesDone); long.TryParse(p[4], out bytesTotal);
                progressFile.Text = Loc.F("pkg_extracting", p[5]);
                progressNumbers.Text = Loc.F("pkg_progress", bytesDone / (1024 * 1024), bytesTotal / (1024 * 1024), filesDone, filesTotal);
                progressBar.Value = bytesTotal > 0 ? (int)Math.Min(1000, bytesDone * 1000 / bytesTotal) : 0;
            }
            else if (line.StartsWith("error: "))
            {
                progressTitle.Text = Loc.F("pkg_error", line.Substring(7));
                progressCancel.Text = Loc.T("close");
            }
            else if (line == "done")
            {
                progressBar.Value = 1000;
                progressTitle.Text = Loc.F("pkg_done", pkgKind == "patch" ? Loc.T("pkg_kind_patch") : Loc.T("pkg_kind_base"), pkgTarget);
                progressFile.Text = "";
                progressCancel.Text = Loc.T("close");
                RefreshReadyCheck();
            }
        }

        void OnPkgExited()
        {
            if (pkgProcess == null) return;
            int code = -1;
            try { code = pkgProcess.ExitCode; } catch (Exception) { }
            pkgProcess = null;
            if (code != 0 && progressCancel.Text != Loc.T("close"))
            {
                progressTitle.Text = Loc.T("cancelled");
                progressCancel.Text = Loc.T("close");
            }
            RefreshReadyCheck();
        }

        void CancelOrClosePkg()
        {
            if (pkgProcess != null)
            {
                try { pkgProcess.Kill(); } catch (Exception) { }
                progressTitle.Text = Loc.T("cancelled");
                progressCancel.Text = Loc.T("close");
                return;
            }
            progressPanel.Visible = false;
        }

        // ------------------------------------------------------------------ bindings UI
        void RefreshBindList()
        {
            bindList.Items.Clear();
            foreach (var a in actions)
            {
                var item = new ListViewItem(a.Label) { Tag = a };
                item.SubItems.Add(bindings[a.Id]);
                bindList.Items.Add(item);
            }
        }

        bool ImageToBox(int ix, int iy, out float bx, out float by)
        {
            bx = by = 0;
            if (padImage == null) return false;
            float scale = Math.Min((float)padBox.Width / padImage.Width, (float)padBox.Height / padImage.Height);
            float ox = (padBox.Width - padImage.Width * scale) / 2f;
            float oy = (padBox.Height - padImage.Height * scale) / 2f;
            bx = ox + ix * scale; by = oy + iy * scale;
            return true;
        }

        void PadPaint(object sender, PaintEventArgs e)
        {
            if (padImage == null)
            {
                e.Graphics.DrawString("ps4_pad.png ?", Font, Brushes.Red, 10, 10);
                return;
            }
            using (var font = new Font("Segoe UI Semibold", 8))
            using (var marker = new SolidBrush(Theme.Accent))
            using (var badge = new SolidBrush(Theme.Canvas))
            foreach (var a in actions)
            {
                float bx, by;
                if (!ImageToBox(a.X, a.Y, out bx, out by)) continue;
                bool active = capturing == a;
                var brush = active ? Brushes.White : marker;
                e.Graphics.FillEllipse(brush, bx - 6, by - 6, 12, 12);
                e.Graphics.DrawEllipse(Pens.Black, bx - 6, by - 6, 12, 12);
                var text = bindings[a.Id];
                var size = e.Graphics.MeasureString(text, font);
                e.Graphics.FillRectangle(badge, bx + 7, by - size.Height / 2, size.Width + 2, size.Height);
                e.Graphics.DrawString(text, font, Brushes.White, bx + 8, by - size.Height / 2);
            }
        }

        void PadClick(object sender, MouseEventArgs e)
        {
            PadAction best = null; float bestDist = 24f;
            foreach (var a in actions)
            {
                float bx, by;
                if (!ImageToBox(a.X, a.Y, out bx, out by)) continue;
                float d = (float)Math.Sqrt((bx - e.X) * (bx - e.X) + (by - e.Y) * (by - e.Y));
                if (d < bestDist) { bestDist = d; best = a; }
            }
            if (best != null) BeginCapture(best);
        }

        void BeginCapture(PadAction a)
        {
            capturing = a;
            captureLabel.Text = Loc.F("press_key", a.Label);
            padBox.Invalidate();
            Focus();
        }

        void OnKeyDown(object sender, KeyEventArgs e)
        {
            if (capturing == null) return;
            e.Handled = true; e.SuppressKeyPress = true;
            if (e.KeyCode == Keys.Escape) { capturing = null; captureLabel.Text = ""; padBox.Invalidate(); return; }
            var name = KeyName(e.KeyCode);
            if (name == null) { captureLabel.Text = Loc.T("key_unusable"); return; }
            bindings[capturing.Id] = name;
            captureLabel.Text = capturing.Label + " = " + name;
            capturing = null;
            RefreshBindList();
            padBox.Invalidate();
            RefreshReadyCheck();
        }

        // WinForms key -> name understood by the input config
        static string KeyName(Keys k)
        {
            if (k >= Keys.A && k <= Keys.Z) return k.ToString().ToLowerInvariant();
            if (k >= Keys.D0 && k <= Keys.D9) return ((int)(k - Keys.D0)).ToString();
            if (k >= Keys.F1 && k <= Keys.F12) return "f" + ((int)(k - Keys.F1) + 1);
            if (k >= Keys.NumPad0 && k <= Keys.NumPad9) return "kp" + ((int)(k - Keys.NumPad0));
            switch (k)
            {
                case Keys.Up: return "up";
                case Keys.Down: return "down";
                case Keys.Left: return "left";
                case Keys.Right: return "right";
                case Keys.Space: return "space";
                case Keys.Enter: return "enter";
                case Keys.Tab: return "tab";
                case Keys.Back: return "backspace";
                case Keys.Delete: return "delete";
                case Keys.Insert: return "insert";
                case Keys.Home: return "home";
                case Keys.End: return "end";
                case Keys.PageUp: return "pgup";
                case Keys.PageDown: return "pgdown";
                case Keys.CapsLock: return "capslock";
                case Keys.ShiftKey: case Keys.LShiftKey: return "lshift";
                case Keys.RShiftKey: return "rshift";
                case Keys.ControlKey: case Keys.LControlKey: return "lctrl";
                case Keys.RControlKey: return "rctrl";
                case Keys.Menu: case Keys.LMenu: return "lalt";
                case Keys.RMenu: return "ralt";
                case Keys.Decimal: return "kpperiod";
                case Keys.Divide: return "kpslash";
                case Keys.Multiply: return "kpasterisk";
                case Keys.Subtract: return "kpminus";
                case Keys.Add: return "kpplus";
                case Keys.Oemcomma: return "comma";
                case Keys.OemPeriod: return "period";
                case Keys.OemQuestion: return "slash";
                case Keys.OemSemicolon: return "semicolon";
                case Keys.OemQuotes: return "apostrophe";
                case Keys.OemOpenBrackets: return "lbracket";
                case Keys.OemCloseBrackets: return "rbracket";
                case Keys.OemMinus: return "minus";
                case Keys.Oemplus: return "equals";
                case Keys.Oemtilde: return "grave";
                case Keys.OemPipe: return "backslash";
            }
            return null;
        }

        // ------------------------------------------------------------------ save / run
        bool SaveAll()
        {
            try
            {
                ApplyPromptFont();
                SaveBindings();
                SaveConfig();
                return true;
            }
            catch (Exception ex)
            {
                MessageBox.Show(this, Loc.F("save_fail", ex.Message), "NHL24 PC", MessageBoxButtons.OK, MessageBoxIcon.Error);
                return false;
            }
        }

        void ApplyPromptFont()
        {
            if (promptLayoutBox == null || !File.Exists(Path.Combine(GameFolder, "eboot.bin"))) return;
            string layout = promptLayoutBox.SelectedIndex == 1 ? "xbox" :
                promptLayoutBox.SelectedIndex == 2 ? "nintendo" : "playstation";
            string folder = Path.GetFullPath(GameFolder);
            if (layout == promptFontCheckedLayout &&
                String.Equals(folder, promptFontCheckedFolder, StringComparison.OrdinalIgnoreCase)) return;
            promptFontCheckedLayout = layout;
            promptFontCheckedFolder = folder;
            string helper = Path.Combine(baseDir, "tools", "font-helper", "nhl24-font-patch.exe");
            if (!File.Exists(helper))
            {
                string previous = Convert.ToString(LauncherValue("prompt_font_layout", "playstation"));
                if (layout != "playstation" || previous != "playstation")
                    ReportPromptFontProblem("the font patch tool is missing");
                return;
            }
            // The tool is only run when its inputs changed since the last successful run: the layout,
            // the game folder, the patched index file or the tool itself.
            string stamp = PromptFontStamp(layout, folder, helper);
            if (stamp == Convert.ToString(LauncherValue("prompt_font_stamp", ""))) return;

            string error;
            int exitCode;
            try
            {
                var psi = new ProcessStartInfo(helper) { UseShellExecute = false, CreateNoWindow = true,
                    WindowStyle = ProcessWindowStyle.Hidden, WorkingDirectory = baseDir, RedirectStandardError = true,
                    Arguments = "--game " + QuoteArgument(folder) + " --layout " + layout };
                Cursor = Cursors.WaitCursor;
                using (var process = Process.Start(psi))
                {
                    error = process.StandardError.ReadToEnd();
                    process.WaitForExit();
                    exitCode = process.ExitCode;
                }
            }
            catch (Exception ex)
            {
                error = ex.Message;
                exitCode = -1;
            }
            finally
            {
                Cursor = Cursors.Default;
            }
            if (exitCode != 0)
            {
                ReportPromptFontProblem(String.IsNullOrWhiteSpace(error) ?
                    (exitCode == 2 ? "this game version is not supported by the font patch tool" :
                     "the font patch tool exited with code " + exitCode) : error.Trim());
                return;
            }
            Launcher["prompt_font_layout"] = layout;
            Launcher["prompt_font_stamp"] = PromptFontStamp(layout, folder, helper);
        }

        static string PromptFontStamp(string layout, string folder, string helper)
        {
            var toc = new FileInfo(Path.Combine(folder, "Data", "Gen4b", "globals.toc"));
            var tool = new FileInfo(helper);
            return String.Join("|", layout, folder.ToLowerInvariant(),
                toc.Exists ? toc.Length + ":" + toc.LastWriteTimeUtc.Ticks : "-",
                tool.Length + ":" + tool.LastWriteTimeUtc.Ticks);
        }

        void ReportPromptFontProblem(string reason)
        {
            string line = "Controls reference font not updated: " + reason;
            if (statusLabel != null) statusLabel.Text = line;
            try
            {
                string logDir = Path.Combine(baseDir, "user", "log");
                Directory.CreateDirectory(logDir);
                File.WriteAllText(Path.Combine(logDir, "launcher.log"),
                    DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss") + " " + line + Environment.NewLine);
            }
            catch (Exception) { }
        }

        static string QuoteArgument(string value)
        {
            var result = new StringBuilder("\"");
            int backslashes = 0;
            foreach (char c in value)
            {
                if (c == '\\') { backslashes++; continue; }
                if (c == '"') result.Append('\\', backslashes * 2 + 1);
                else result.Append('\\', backslashes);
                result.Append(c);
                backslashes = 0;
            }
            result.Append('\\', backslashes * 2);
            return result.Append('"').ToString();
        }

        void SaveAllSilently()
        {
            try { SaveBindings(); SaveConfig(); } catch (Exception) { }
        }

        Panel BuildDiagnosticsTab()
        {
            var page = new Panel { Text = Loc.T("tab_diagnostics"), BackColor = Theme.Surface };
            var title = new SectionTitle { Left = 24, Top = 20, Width = 760, Text = Loc.T("diag_title") };
            var description = new Label { Left = 24, Top = 74, Width = 760, Height = 36,
                Font = Theme.Body, ForeColor = Theme.Muted, Text = Loc.T("diag_description") };
            fpsOverlayBox = new CheckBox { Left = 24, Top = 112, Width = 400, Height = 28,
                Font = Theme.Body, ForeColor = Color.White, Text = Loc.T("diag_fps"),
                Checked = ToBool(LauncherValue("show_fps", false), false) };
            diagMarkerOnlyBox = new CheckBox { Left = 24, Top = 145, Width = 760, Height = 28,
                Font = Theme.Body, ForeColor = Color.White, Text = Loc.T("diag_marker_only"),
                Checked = ToBool(LauncherValue("diag_marker_only", true), true) };
            var play = new FlatButton { Left = 24, Top = 190, Width = 220, Height = 36, Text = Loc.T("diag_play") };
            play.SetAccent(true);
            play.Click += delegate { if (SaveAll()) RunGame(true); };
            var logs = new FlatButton { Left = 260, Top = 190, Width = 160, Height = 36, Text = Loc.T("diag_logs") };
            logs.Click += delegate { OpenDiagnosticFolder("log"); };
            var captures = new FlatButton { Left = 436, Top = 190, Width = 160, Height = 36, Text = Loc.T("diag_captures") };
            captures.Click += delegate { OpenDiagnosticFolder("captures"); };
            diagRecordOnPlayBox = new CheckBox { Left = 24, Top = 245, Width = 760, Height = 28,
                Font = Theme.Body, ForeColor = Color.White, Text = Loc.T("diag_record_on_play"),
                Checked = ToBool(LauncherValue("diag_record_on_play", false), false) };
            loadingIndicatorBox = new CheckBox { Left = 24, Top = 278, Width = 760, Height = 28,
                Font = Theme.Body, ForeColor = Color.White, Text = Loc.T("loading_indicator"),
                Checked = ToBool(LauncherValue("show_loading_indicator", true), true) };
            page.Controls.AddRange(new Control[] { title, description, fpsOverlayBox, diagMarkerOnlyBox,
                play, logs, captures, diagRecordOnPlayBox, loadingIndicatorBox });
            return page;
        }

        void OpenDiagnosticFolder(string name)
        {
            var folder = Path.Combine(baseDir, "user", name);
            try
            {
                Directory.CreateDirectory(folder);
                Process.Start(new ProcessStartInfo(folder) { UseShellExecute = true });
            }
            catch (Exception ex)
            {
                MessageBox.Show(this, Loc.F("diag_open_failed", ex.Message), Text, MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
        }

        void RunGame(bool diagnostics = false)
        {
            if (diagnosticGame != null)
            {
                if (!diagnosticGame.HasExited)
                {
                    MessageBox.Show(this, Loc.T("diag_running"), Text, MessageBoxButtons.OK, MessageBoxIcon.Information);
                    return;
                }
                diagnosticGame.Dispose();
                diagnosticGame = null;
            }
            if (!File.Exists(gameExe))
            {
                MessageBox.Show(this, Loc.F("no_exe", gameExe), "NHL24 PC", MessageBoxButtons.OK, MessageBoxIcon.Error);
                return;
            }
            var eboot = Path.GetFullPath(Path.Combine(GameFolder, "eboot.bin"));
            if (!File.Exists(eboot))
            {
                MessageBox.Show(this, Loc.T("game_missing"), Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }
            var psi = new ProcessStartInfo(gameExe) { WorkingDirectory = baseDir, UseShellExecute = false,
                Arguments = "-g \"" + eboot + "\"" };
            psi.EnvironmentVariables["NHLPORT_PROMPT_LAYOUT"] = Convert.ToString(LauncherValue("prompt_layout", "playstation"));
            if (File.Exists(Path.Combine(baseDir, "user", "patches", "nhl24.xml")))
                psi.Arguments += " -p nhl24.xml";
            if (diagnostics || diagRecordOnPlayBox.Checked)
            {
                psi.EnvironmentVariables["NHLPORT_DIAG"] = "1";
                psi.EnvironmentVariables["NHLPORT_DIAG_FRAMES"] = "1";
                psi.EnvironmentVariables["NHLPORT_DIAG_MARKER_ONLY"] =
                    !diagnostics || diagMarkerOnlyBox.Checked ? "1" : "0";
            }
            if (fpsOverlayBox != null && fpsOverlayBox.Checked)
                psi.Arguments += " --show-fps";
            if (loadingIndicatorBox != null && !loadingIndicatorBox.Checked)
                psi.EnvironmentVariables["NHLPORT_LOADING_INDICATOR"] = "0";
            // Built-in sharpening: switch off the ReShade Vulkan layer for the game only (the layer's own
            // disable_environment switch), so ReShade and the built-in pass never run together.
            if (sharpenModeBox == null || sharpenModeBox.SelectedIndex == 0)
                psi.EnvironmentVariables["DISABLE_VK_LAYER_reshade_1"] = "1";
            if (anisoBox != null)
                psi.EnvironmentVariables["NHLPORT_FORCE_ANISO"] = anisoBox.Checked ? "16" : "0";
            if (highGfxBox != null ? highGfxBox.Checked : Convert.ToBoolean(LauncherValue("high_graphics", true)))
                psi.EnvironmentVariables["NHLPORT_GRAPHICS_HIGH"] = "1";
            if (ultraShadowsBox != null ? ultraShadowsBox.Checked : Convert.ToBoolean(LauncherValue("ultra_shadows", false)))
                psi.EnvironmentVariables["NHLPORT_SHADOWS_ULTRA"] = "1";
            float runLodVal = 0.0f;
            int runLodIdx = lodBiasBox != null ? lodBiasBox.SelectedIndex : 1;
            if (runLodIdx == 1) runLodVal = -0.10f;
            else if (runLodIdx == 2) runLodVal = -0.25f;
            else runLodVal = 0.0f;
            psi.EnvironmentVariables["NHLPORT_LOD_BIAS"] = runLodVal.ToString("0.00", System.Globalization.CultureInfo.InvariantCulture);
            try
            {
                var process = Process.Start(psi);
                if (diagnostics)
                    diagnosticGame = process;
                else
                {
                    process.Dispose();
                    Close();
                }
            }
            catch (Exception ex)
            {
                MessageBox.Show(this, Loc.F("play_failed", ex.Message), Text, MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
        }

        [STAThread]
        public static void Main(string[] args)
        {
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            try
            {
                Application.Run(new LauncherForm(Array.IndexOf(args, "--advanced") >= 0));
            }
            catch (Exception ex)
            {
                try
                {
                    File.WriteAllText(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "launcher_crash.log"), ex.ToString());
                }
                catch { }
                MessageBox.Show(ex.ToString(), "NHL24 Launcher Error", MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
        }
    }
}
