// layout.cs (Port 12-26) - the window at many display scalings, screens, Windows text sizes and fonts: no text cut off, nothing over something else, nothing outside. layout.exe OUTDIR
using System; using System.Collections.Generic; using System.Drawing; using System.IO; using System.Reflection; using System.Windows.Forms; using DplVitaFiles;
static class LayoutTest
{
    static int bad, checks; static bool pixels; static string at = ""; static float real;
    static void No(string s) { if (++bad <= 40) Console.WriteLine("BAD " + at + ": " + s); }
    static string Name(Control c) { return c.GetType().Name + " \"" + (c.Text.Length > 30 ? c.Text.Substring(0, 30) : c.Text) + "\""; }
    // the pixels: the same text drawn in a much larger box must have as much ink as in the box it has (cut-off text has less)
    static int Ink(Control c)
    {
        using (Bitmap m = new Bitmap(c.Width, c.Height, System.Drawing.Imaging.PixelFormat.Format32bppArgb))
        {
            c.DrawToBitmap(m, new Rectangle(0, 0, c.Width, c.Height)); System.Drawing.Imaging.BitmapData d = m.LockBits(new Rectangle(0, 0, m.Width, m.Height), System.Drawing.Imaging.ImageLockMode.ReadOnly, m.PixelFormat);
            int[] px = new int[m.Width * m.Height]; System.Runtime.InteropServices.Marshal.Copy(d.Scan0, px, 0, px.Length); m.UnlockBits(d); int bg = c.Parent.BackColor.ToArgb(), n = 0; foreach (int v in px) if (Math.Abs((v & 255) - (bg & 255)) + Math.Abs((v >> 8 & 255) - (bg >> 8 & 255)) > 60) ++n; return n;
        }
    }
    static void Drawn(Control c)
    {
        if (c.Text.Length == 0 || c is Button) return; Rectangle was = c.Bounds; int a = Ink(c); c.Height = was.Height + 3 * c.Font.Height; int b = Ink(c); c.Bounds = was;
        if (Math.Abs(a - b) > Math.Max(12, b / 200)) No(Name(c) + ": drawn text is cut off, ink " + a + " of " + b);
    }
    static void Look1(Control p)
    {
        Rectangle room = p.ClientRectangle; List<Control> k = new List<Control>(); foreach (Control c in p.Controls) if (c.Width > 0) k.Add(c);
        foreach (Control c in k)
        {
            ++checks; if (!(p is Panel && ((Panel)p).AutoScroll) && !room.Contains(c.Bounds)) No(Name(c) + " " + c.Bounds + " outside " + Name(p) + " " + room);
            if (c is Label && c.Text.Length > 0) { Size n = c.GetPreferredSize(new Size(c.Width, 0)); if (n.Height > c.Height || n.Width > c.Width + 1) No(Name(c) + " needs " + n + " has " + c.Size); }
            if (c is RadioButton || c is CheckBox) { Size one = TextRenderer.MeasureText(c.Text, c.Font), all = c.GetPreferredSize(Size.Empty); int tw = c.Width - (all.Width - one.Width); Size n = TextRenderer.MeasureText(c.Text, c.Font, new Size(tw, 0), TextFormatFlags.WordBreak); if (n.Height > c.Height || n.Width > tw + 1) No(Name(c) + " text needs " + n + " has " + tw + " x " + c.Height); }
            if (c is Button) { Size t = TextRenderer.MeasureText(c.Text, c.Font); if (t.Width > c.Width - 4 || t.Height > c.Height - 2) No(Name(c) + " text " + t + " has " + c.Size); }
            if (pixels && (c is Label || c is RadioButton || c is CheckBox)) Drawn(c);
            TextBox b = c as TextBox; if (b != null && !b.Multiline && b.Height < b.PreferredHeight) No(Name(c) + " too low");
            foreach (Control d in k) if (d != c && c.Bounds.IntersectsWith(d.Bounds)) No(Name(c) + " " + c.Bounds + " over " + Name(d) + " " + d.Bounds);
            Look1(c);
        }
    }
    static object Get(object o, string n) { return o.GetType().GetField(n, BindingFlags.NonPublic | BindingFlags.Instance).GetValue(o); }
    static void Call(object o, string n, params object[] a) { o.GetType().GetMethod(n, BindingFlags.NonPublic | BindingFlags.Instance).Invoke(o, a); }
    static void Go() { for (int i = 0; i < 3; ++i) Application.DoEvents(); }
    static void One(float pc, float text, string fam, Size screen, string shot)
    {
        Look.Dpi = 96F * pc / 100F; Look.Text = text; Look.Family = fam; Look.Make(real); at = pc + " % text " + text + " " + fam + " " + screen.Width + "x" + screen.Height;
        pixels = shot != null || text == 1F || text == 1.5F; MainForm f = new MainForm(); f.StartPosition = FormStartPosition.Manual; f.Location = new Point(-6000, 0); f.ShowInTaskbar = false; f.Show(); f.Room(screen); Go();
        if (f.Width > screen.Width || f.Height > screen.Height) No("the window " + f.Size + " is larger than the screen's free part");
        Panel view = (Panel)Get(f, "view"); DiscBox r = (DiscBox)Get(f, "retail"), p = (DiscBox)Get(f, "proto");
        for (int st = 0; st < 4; ++st)
        {
            if (st == 1) { Call(r, "Say", "Right version: Xbox, USA / Europe (English, French, German, Spanish, Italian), program dated February 15, 2006.", Look.Good); r.Ok = true;
                Call(p, "Say", "Not the right version. Its program is dated March 14, 2006 (3,293,184 bytes) and is named \"Driver: Parallel Lines\". Needed: the Xbox prototype of January 6, 2006, 14:38. A second long sentence, to have more than two lines here.", Look.Bad); p.Ok = true; Call(f, "Fresh"); }
            if (st == 2) { Call(f, "Lock", true); Call(f, "Set", Get(f, "now"), "Copying DRIVER4.L08 and checking it against the list of the disc's files   about 12 min left"); ((ProgressBar)Get(f, "bar")).Value = 430; for (int i = 0; i < 12; ++i) Call(f, "Say", "DRIVER4.L0" + i + ": copied and checked."); }
            if (st == 3) { f.Size = new Size(f.MinimumSize.Width, Math.Min(screen.Height, f.Height)); }   // as narrow as it goes
            Go(); if (view.ClientSize.Height < view.Height) No("state " + st + ": a sideways scroll bar, view " + view.ClientSize + " page " + Get(f, "page").GetType().GetProperty("Bounds").GetValue(Get(f, "page"), null)); string was = at; at += " state " + st; Look1(f); at = was;
            if (shot != null) using (Bitmap m = new Bitmap(f.Width, f.Height)) { f.DrawToBitmap(m, new Rectangle(0, 0, f.Width, f.Height)); m.Save(shot + "_" + st + ".png"); }
        }
        if (pc == 150 && text == 1F && fam == "Segoe UI" && screen.Width == 1920) { f.Size = new Size(Look.P(752) + (f.Width - f.ClientSize.Width), 1040 + (f.Height - f.ClientSize.Height) - 53); Go(); Panel pg = (Panel)Get(f, "page"); if (pg.Height > view.Height) No("a 1080p screen at 150 % has to scroll: " + pg.Height + " in " + view.Height); }   // (53: the title bar and frame at 150 %; this display's own are larger)
        f.Close(); f.Dispose();
    }
    [STAThread] static int Main(string[] a)
    {
        Application.EnableVisualStyles(); Application.SetCompatibleTextRenderingDefault(false); using (Graphics g = Graphics.FromHwnd(IntPtr.Zero)) real = g.DpiX; Console.WriteLine("this display: " + real + " dpi");
        Size[] scr = { new Size(1280, 680), new Size(1366, 728), new Size(1920, 1040), new Size(3840, 2040) }; float[] pcs = { 100, 125, 150, 175, 200, 225, 250, 300 }; int n = 0; int part = a.Length > 1 ? int.Parse(a[1]) : -1; if (part >= 0) pcs = new float[] { pcs[part * 2], pcs[part * 2 + 1] };
        foreach (float pc in pcs) foreach (Size s in scr) foreach (float t in new float[] { 1F, 1.25F, 1.5F, 2.25F }) { One(pc, t, "Segoe UI", s, null); ++n; }
        if (part <= 0) foreach (string fam in new string[] { "Tahoma", "Verdana", "Microsoft Sans Serif", "Arial", "Courier New" }) foreach (float pc in new float[] { 100, 150, 250 }) { One(pc, 1F, fam, scr[2], null); ++n; }
        if (part <= 0) { One(100, 1F, "Segoe UI", scr[2], Path.Combine(a[0], "p100")); One(150, 1F, "Segoe UI", scr[2], Path.Combine(a[0], "p150")); One(250, 1F, "Segoe UI", scr[3], Path.Combine(a[0], "p250")); One(150, 1.5F, "Segoe UI", scr[1], Path.Combine(a[0], "small")); n += 4; }
        Console.WriteLine(n + " windows, " + checks + " checks, " + bad + " BAD"); return bad == 0 ? 0 : 1;
    }
}
