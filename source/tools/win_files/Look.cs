// Look.cs (Port 12-26) - sizes and colours of the window. Every size comes from the text itself, measured in its real font: display scaling (100 % to 400 %), Windows'
// own "Text size" setting (Settings > Accessibility) and a missing font all only make boxes larger, never cut text off.
using System;
using System.Drawing;
using System.Windows.Forms;
using Microsoft.Win32;

namespace DplVitaFiles
{
    public static class Look
    {
        public static float Dpi = 96F, Text = 1F; public static string Family = "Segoe UI";                  // (the tests set these before the window is made)
        public static Font Normal, Bold, Head, Go;
        public static Color Paper, Back, Ink, Dim, Good, Bad;
        public static void Read()                                                                             // the PC's own values
        {
            using (Graphics g = Graphics.FromHwnd(IntPtr.Zero)) Dpi = g.DpiX;
            try { object o = Registry.GetValue(@"HKEY_CURRENT_USER\Software\Microsoft\Accessibility", "TextScaleFactor", 100); if (o is int) Text = Math.Max(100, Math.Min(225, (int)o)) / 100F; } catch (Exception) { }
            using (Font f = new Font(Family, 9F)) if (f.Name != Family) Family = SystemFonts.MessageBoxFont.FontFamily.Name;   // not on this PC: Windows' own dialog font
        }
        public static void Make(float real)                                                                   // real = the display's own DPI: a font in points already grows with it
        {
            float k = Text * Dpi / real; string semi = Family + " Semibold"; bool has; using (Font f = new Font(semi, 9F)) has = f.Name == semi;
            Normal = new Font(Family, 9F * k); Bold = has ? new Font(semi, 11F * k) : new Font(Family, 11F * k, FontStyle.Bold); Head = has ? new Font(semi, 15F * k) : new Font(Family, 15F * k, FontStyle.Bold); Go = has ? new Font(semi, 10F * k) : new Font(Family, 10F * k, FontStyle.Bold);
            bool hc = SystemInformation.HighContrast;                                                         // a high contrast theme: only its own colours
            Paper = hc ? SystemColors.Window : Color.White; Back = hc ? SystemColors.Control : Color.FromArgb(243, 244, 246); Ink = hc ? SystemColors.WindowText : Color.FromArgb(20, 20, 24);
            Dim = hc ? SystemColors.WindowText : Color.FromArgb(80, 80, 80); Good = hc ? SystemColors.WindowText : Color.FromArgb(16, 110, 40); Bad = hc ? SystemColors.WindowText : Color.FromArgb(180, 30, 20);
        }
        public static int P(float n) { return (int)Math.Round(n * Dpi / 96F * (1F + (Text - 1F) / 2F)); }      // a gap or a picture size
        public static Label Words(string s, Font f, Color c) { Label l = new Label(); l.AutoSize = false; l.UseMnemonic = false; l.Text = s; l.Font = f; l.ForeColor = c; return l; }
        public static int High(Control c, int w)                                                              // how high c's text is at this width (Windows Forms itself does not say it for a check box or radio button)
        {
            Size s = c.GetPreferredSize(new Size(w, 0)); if (!(c is ButtonBase) || s.Width <= w) return s.Height;
            int one = TextRenderer.MeasureText(c.Text, c.Font).Width, mark = Math.Max(0, c.GetPreferredSize(Size.Empty).Width - one) + P(4);
            return Math.Max(s.Height, TextRenderer.MeasureText(c.Text, c.Font, new Size(Math.Max(20, w - mark), 0), TextFormatFlags.WordBreak).Height + c.Font.Height / 2);   // (it leaves out a line that has not all its height: half a line more)
        }
        // c at (x, y), w wide, as high as its text needs there; returns the y under it
        public static int Put(Control c, int x, int y, int w)
        {
            int h = High(c, w); Label l = c as Label; if (l != null && l.Text.Length == 0) h = l.Font.Height;
            c.SetBounds(x, y, w, h); return y + h;
        }
        public static Size Need(Button b) { Size t = TextRenderer.MeasureText(b.Text, b.Font); return new Size(t.Width + P(20), t.Height + P(10)); }
        // buttons from left to right starting at x, on a new line when one does not fit before right; returns the y under them
        public static int Row(Button[] b, int x, int y, int right, int gap)
        {
            int at = x, h = 0; foreach (Button k in b) h = Math.Max(h, Need(k).Height);
            foreach (Button k in b) { int w = Math.Min(Need(k).Width, right - x); if (at > x && at + w > right) { at = x; y += h + gap; } k.SetBounds(at, y, w, h); at += w + gap; }
            return y + h;
        }
        public static int RowWidth(Button[] b, int gap) { int w = -gap; foreach (Button k in b) w += Need(k).Width + gap; return w; }
    }
}
