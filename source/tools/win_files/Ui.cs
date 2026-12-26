// Ui.cs (Port 12-24) - the window, and the same work from a command line: DPLVitaFiles.exe --retail IMAGE --proto IMAGE --mode media|raw [--speech] --out FOLDER [--log FILE]
using System;
using System.Collections.Generic;
using System.Drawing;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;

namespace DplVitaFiles
{
    public class DiscBox : Panel                                               // one disc: a title, what to pick, the path, the verdict
    {
        public readonly bool Proto; public string Picked; public bool Ok; public event Action Changed = delegate { };
        readonly TextBox path = new TextBox(); readonly Label title, need, verdict; readonly Button pick = new Button(), folder = new Button(), clear = new Button(); int ask; public event Action Grew = delegate { };
        public DiscBox(bool isProto, string name, string wants)
        {
            Proto = isProto; AllowDrop = true; BackColor = Look.Paper; ForeColor = Look.Ink; BorderStyle = BorderStyle.FixedSingle;
            title = Look.Words(name, Look.Bold, Look.Ink); need = Look.Words(wants, Look.Normal, Look.Dim); verdict = Look.Words("Nothing chosen yet.", Look.Normal, Look.Dim);
            path.ReadOnly = true; path.BackColor = Look.Paper; path.ForeColor = Look.Ink; path.AccessibleName = name;
            pick.Text = "Choose image..."; folder.Text = "Folder..."; clear.Text = "Clear"; clear.Enabled = false; foreach (Button b in new Button[] { pick, folder, clear }) b.UseVisualStyleBackColor = true;
            Controls.AddRange(new Control[] { title, need, path, pick, folder, clear, verdict });
            pick.Click += delegate
            {
                using (OpenFileDialog d = new OpenFileDialog()) { d.Title = name; d.Filter = "Xbox disc image (*.iso;*.xiso;*.bin;*.cue)|*.iso;*.xiso;*.bin;*.cue|All files (*.*)|*.*"; if (d.ShowDialog(FindForm()) == DialogResult.OK) Take(d.FileName); }
            };
            folder.Click += delegate
            {
                using (FolderBrowserDialog d = new FolderBrowserDialog()) { d.Description = "The folder with this disc's files (default.xbe, driver4.img, driver4.L00 ...)"; d.ShowNewFolderButton = false; if (d.ShowDialog(FindForm()) == DialogResult.OK) Take(d.SelectedPath); }
            };
            clear.Click += delegate { ++ask; Picked = null; Ok = false; path.Text = ""; clear.Enabled = false; Say("Nothing chosen yet.", Look.Dim); Changed(); };
            DragEnter += delegate(object s, DragEventArgs e) { if (e.Data.GetDataPresent(DataFormats.FileDrop)) e.Effect = DragDropEffects.Copy; };
            DragDrop += delegate(object s, DragEventArgs e) { string[] f = e.Data.GetData(DataFormats.FileDrop) as string[]; if (f != null && f.Length > 0) Take(f[0]); };
        }
        void Say(string t, Color c) { verdict.Text = t; verdict.ForeColor = c; Grew(); }
        public int Fit(int w)                                                  // everything placed for this width; returns the height it needs
        {
            int m = Look.P(12), r = w - m - 2, g = Look.P(6), y = Look.Put(title, m, Look.P(8), r - m); y = Look.Put(need, m, y + Look.P(2), r - m) + Look.P(6);
            Button[] b = { pick, folder, clear }; int bw = Look.RowWidth(b, g), h = Look.Need(pick).Height;
            if (r - m - bw >= Look.P(180)) { path.SetBounds(m, y + (h - path.PreferredHeight) / 2, r - m - bw - g, path.PreferredHeight); y = Look.Row(b, r - bw, y, r, g); }
            else { path.SetBounds(m, y, r - m, path.PreferredHeight); y = Look.Row(b, m, y + path.PreferredHeight + g, r, g); }   // a narrow window: the buttons under the path
            return Look.Put(verdict, m, y + Look.P(6), r - m) + Look.P(8) + 2;
        }
        void Take(string p)
        {
            int me = ++ask; Picked = p; Ok = false; path.Text = p; clear.Enabled = true; Say("Looking at it...", Look.Dim); Changed();
            ThreadPool.QueueUserWorkItem(delegate
            {
                Verdict v = Check.Look(p, Proto);
                try { BeginInvoke((Action)delegate { if (me != ask) return; Ok = v.Ok; Say(v.Text, v.Ok ? Look.Good : Look.Bad); Changed(); }); } catch (InvalidOperationException) { }
            });
        }
    }

    public class MainForm : Form
    {
        readonly DiscBox retail, proto; readonly RadioButton media = new RadioButton(), raw = new RadioButton(); readonly CheckBox speech = new CheckBox(); readonly Panel view = new Panel(), page = new Panel(), what = new Panel();
        readonly TextBox to = new TextBox(), log = new TextBox(); readonly Button browse = new Button(), go = new Button(), show = new Button(); readonly ProgressBar bar = new ProgressBar(); readonly Label head, sub, same, tl, need, now, end;
        Job job; long last; DateTime t0; bool busy;
        public MainForm()
        {
            Text = "DPL Vita Files"; Font = Look.Normal; BackColor = Look.Back; ForeColor = Look.Ink; AutoScaleMode = AutoScaleMode.None; StartPosition = FormStartPosition.CenterScreen;   // sizes: Look.cs, not Windows Forms' own scaling
            head = Look.Words("Driver: Parallel Lines for PS Vita - game files", Look.Head, Look.Ink); sub = Look.Words("Makes the DPLVita folder from your own disc images. This program contains no game files and downloads nothing.", Look.Normal, Look.Dim);
            retail = new DiscBox(false, "1.  Retail game (needed to play)", "Xbox, USA / Europe (English, French, German, Spanish, Italian), program dated February 15, 2006");
            proto = new DiscBox(true, "2.  Prototype (optional: its own videos, music and spoken lines)", "Xbox prototype of January 6, 2006, 14:38");
            what.BackColor = Look.Paper; what.ForeColor = Look.Ink; what.BorderStyle = BorderStyle.FixedSingle;
            media.Text = "Only its videos and music, as separate files (" + Job.Gb(Job.Need(false, ProtoMode.Media, false)) + ")"; media.Checked = true;
            speech.Text = "also its spoken lines (8 MB)"; speech.Checked = true;
            raw.Text = "The prototype's own disc files, unchanged (" + Job.Gb(Job.Need(false, ProtoMode.Raw, false)) + ")";
            same = Look.Words("The port plays the same videos, music and spoken lines from either one. Menu rows: VIDEOS, MUSIC, DIALOGUE.", Look.Normal, Look.Dim); what.Controls.AddRange(new Control[] { media, speech, raw, same });
            tl = Look.Words("3.  Make the DPLVita folder in:", Look.Bold, Look.Ink); need = Look.Words("", Look.Normal, Look.Dim); now = Look.Words("", Look.Normal, Look.Ink);
            to.Text = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "DPL Vita"); to.AccessibleName = "Output folder"; browse.Text = "Browse...";
            go.Text = "Make the files"; go.Font = Look.Go; bar.Maximum = 1000; foreach (Button b in new Button[] { browse, go, show }) b.UseVisualStyleBackColor = true;
            log.Multiline = true; log.ReadOnly = true; log.ScrollBars = ScrollBars.Vertical; log.BackColor = Look.Paper; log.ForeColor = Look.Ink; log.AccessibleName = "Messages";
            show.Text = "Open the folder"; show.Enabled = false; end = Look.Words("Then copy the folder DPLVita to ux0:data/ on the Vita (USB or FTP).", Look.Normal, Look.Dim);
            page.Controls.AddRange(new Control[] { head, sub, retail, proto, what, tl, to, browse, need, go, now, bar, log, show, end }); view.Dock = DockStyle.Fill; view.HorizontalScroll.Maximum = 0; view.AutoScroll = false; view.HorizontalScroll.Visible = false; view.AutoScroll = true;   /* only an up / down bar: Windows Forms adds a sideways one for nothing */ view.Controls.Add(page); Controls.Add(view);
            retail.Grew += Relay; proto.Grew += Relay; view.Resize += delegate { Relay(); }; Room(Screen.FromPoint(Cursor.Position).WorkingArea.Size);
            retail.Changed += Fresh; proto.Changed += Fresh; media.CheckedChanged += delegate { Fresh(); }; speech.CheckedChanged += delegate { Fresh(); }; to.TextChanged += delegate { Fresh(); };
            browse.Click += delegate { using (FolderBrowserDialog d = new FolderBrowserDialog()) { d.Description = "Where to make the DPLVita folder (or the Vita card's \"data\" folder)"; if (d.ShowDialog(this) == DialogResult.OK) to.Text = d.SelectedPath; } };
            go.Click += delegate { if (job == null) Start(); else { go.Enabled = false; job.Cancel(); } };
            show.Click += delegate { try { System.Diagnostics.Process.Start("explorer.exe", "\"" + Path.Combine(Path.GetFullPath(to.Text), "DPLVita") + "\""); } catch (Exception e) { Say(e.Message); } };
            FormClosing += delegate(object s, FormClosingEventArgs e) { if (job != null) { e.Cancel = true; Say("Still working. Press Stop first."); } };
            Fresh();
        }
        // as large as everything needs, but never larger than the screen's free part (what is left over scrolls); smaller and larger by hand after that
        public void Room(Size free)
        {
            Size frame = Size - ClientSize; int w = Math.Min(Look.P(752), free.Width - frame.Width), h = Fit(w) + 3 * Look.Normal.Height, room = free.Height - frame.Height;   // (six lines of messages where there is room)
            if (h > room) { h = room; w = Math.Min(w + SystemInformation.VerticalScrollBarWidth, free.Width - frame.Width); }
            MinimumSize = new Size(Math.Min(Look.P(400), free.Width), Math.Min(Look.P(320), free.Height)); ClientSize = new Size(w, h); Relay();
        }
        void Relay()
        {
            if (busy || view.Width < 50) return; busy = true; Point at = view.AutoScrollPosition; view.SuspendLayout(); page.SuspendLayout();
            int w = view.Width, h = Fit(w); if (h > view.Height) { w -= SystemInformation.VerticalScrollBarWidth; h = Fit(w); } else { int more = view.Height - h; log.Height += more; end.Top += more; show.Top += more; h = view.Height; }   // room to spare: more lines of messages
            page.SetBounds(at.X, at.Y, w, h); page.ResumeLayout(false); view.ResumeLayout(true); busy = false;
        }
        int Fit(int w)                                                         // everything placed for this width; returns the height it needs
        {
            int m = Look.P(16), r = w - m, g = Look.P(8), y = Look.Put(head, m, Look.P(10), r - m); y = Look.Put(sub, m, y + Look.P(2), r - m) + g;
            foreach (DiscBox d in new DiscBox[] { retail, proto }) { int h = d.Fit(r - m); d.SetBounds(m, y, r - m, h); y += h + g; }
            int i = Look.P(12), ir = r - m - i - 2, x = i + media.GetPreferredSize(Size.Empty).Width + Look.P(24), sw = speech.GetPreferredSize(Size.Empty).Width, q = Look.P(7);
            if (x + sw <= ir) { Look.Put(speech, x, q, sw); q = Look.Put(media, i, q, x - i - Look.P(12)); } else { q = Look.Put(media, i, q, ir - i); q = Look.Put(speech, i + Look.P(22), q + Look.P(2), ir - i - Look.P(22)); }
            q = Look.Put(raw, i, q + Look.P(3), ir - i); q = Look.Put(same, i, q + Look.P(4), ir - i) + Look.P(7) + 2; what.SetBounds(m, y, r - m, q); y += q + g;
            y = Look.Put(tl, m, y, r - m) + Look.P(4); Size bs = Look.Need(browse); int bh = Math.Max(bs.Height, to.PreferredHeight);
            to.SetBounds(m, y + (bh - to.PreferredHeight) / 2, r - m - bs.Width - g, to.PreferredHeight); browse.SetBounds(r - bs.Width, y, bs.Width, bh); y += bh + g;
            Size gs = Look.Need(go); int lw = r - m - gs.Width - g, y1 = Look.Put(now, m, Look.Put(need, m, y, lw) + Look.P(2), lw); go.SetBounds(r - gs.Width, y, gs.Width, gs.Height); y = Math.Max(y1, y + gs.Height) + g;
            bar.SetBounds(m, y, r - m, Look.P(14)); y += Look.P(14) + g; log.SetBounds(m, y, r - m, 3 * Look.Normal.Height + Look.P(8)); y += log.Height + g;
            Size ss = Look.Need(show); if (r - m - ss.Width - g >= Look.P(200)) { int e = Look.Put(end, m, y, r - m - ss.Width - g); show.SetBounds(r - ss.Width, y, ss.Width, ss.Height); if (end.Height < ss.Height) end.Top = y + (ss.Height - end.Height) / 2; y = Math.Max(e, y + ss.Height); }
            else { y = Look.Put(end, m, y, r - m) + Look.P(4); show.SetBounds(m, y, ss.Width, ss.Height); y += ss.Height; }
            return y + Look.P(12);
        }
        void Set(Label l, string s) { if (l.Text == s) return; l.Text = s; if (s.Length > 0 && l.GetPreferredSize(new Size(l.Width, 0)).Height != l.Height) Relay(); }   // (a new line of text: room for it)
        ProtoMode Mode { get { return raw.Checked ? ProtoMode.Raw : ProtoMode.Media; } }
        void Fresh()
        {
            bool bad = (retail.Picked != null && !retail.Ok) || (proto.Picked != null && !proto.Ok), any = retail.Ok || proto.Ok; speech.Enabled = media.Checked;
            Set(need, !any ? "" : "Space needed: " + Job.Gb(Job.Need(retail.Ok, proto.Ok ? Mode : ProtoMode.None, speech.Checked)) + (retail.Ok ? "" : "   (prototype files only)"));
            if (job == null) go.Enabled = any && !bad && to.Text.Trim().Length > 0;
        }
        void Say(string s) { log.AppendText(s + Environment.NewLine); }
        void Lock(bool on) { foreach (Control c in new Control[] { retail, proto, media, raw, speech, to, browse }) c.Enabled = !on; go.Text = on ? "Stop" : "Make the files"; if (!on) Fresh(); }
        void Start()
        {
            Job j = new Job(); j.Retail = retail.Ok ? retail.Picked : null; j.Proto = proto.Ok ? proto.Picked : null; j.Mode = proto.Ok ? Mode : ProtoMode.None; j.Speech = speech.Checked;
            try { j.Out = Path.GetFullPath(to.Text.Trim()); } catch (Exception) { Say("That folder name can't be used."); return; }
            if (string.Equals(Path.GetFileName(j.Out.TrimEnd('\\')), "DPLVita", StringComparison.OrdinalIgnoreCase)) j.Out = Path.GetDirectoryName(j.Out.TrimEnd('\\'));   // the folder itself was picked
            log.Clear(); show.Enabled = false; job = j; last = -1; t0 = DateTime.UtcNow; Lock(true);
            j.Log = delegate(string s) { BeginInvoke((Action)delegate { Say(s); }); };
            j.Progress = delegate(long d, long a, string w)
            {
                long p = a > 0 ? d * 1000 / a : 0; if (p == last && d != a) return; last = p;
                double sec = (DateTime.UtcNow - t0).TotalSeconds; string left = d > 0 && sec > 5 && d < a ? "   about " + Math.Max(1, (int)Math.Ceiling(sec * (a - d) / d / 60)) + " min left" : "";
                BeginInvoke((Action)delegate { bar.Value = (int)Math.Min(1000, p); Set(now, w + left); });
            };
            Thread t = new Thread(delegate()
            {
                string end = null; bool ok = false;
                try { j.Run(); ok = true; }
                catch (OperationCanceledException) { end = "Stopped. Files already finished stay; the next run goes on from there."; }
                catch (StopException e) { end = e.Message; }
                catch (Exception e) { end = "It did not work: " + e.Message; }
                BeginInvoke((Action)delegate { job = null; if (end != null) Say(end); Set(now, ok ? "Done." : "Not finished."); if (!ok) bar.Value = 0; show.Enabled = ok; Lock(false); });
            }); t.IsBackground = true; t.Start();
        }
    }

    public static class Program
    {
        [DllImport("kernel32.dll")] static extern bool AttachConsole(int pid);
        [STAThread]
        public static int Main(string[] a)
        {
            if (a.Length == 0) { Application.EnableVisualStyles(); Application.SetCompatibleTextRenderingDefault(false); Look.Read(); Look.Make(Look.Dpi); Application.Run(new MainForm()); return 0; }
            AttachConsole(-1); Job j = new Job(); string logf = null; j.Mode = ProtoMode.Media; bool look = false;
            StringBuilder all = new StringBuilder(); Action<string> say = delegate(string s) { all.AppendLine(s); try { Console.WriteLine(s); } catch (IOException) { } };
            int rc = 1;
            try
            {
                for (int i = 0; i < a.Length; ++i)
                {
                    string v = i + 1 < a.Length ? a[i + 1] : null;
                    if (a[i] == "--speech") { j.Speech = true; continue; }
                    if (a[i] == "--look") { look = true; continue; }
                    if (v == null) throw new StopException("Usage: DPLVitaFiles.exe --retail IMAGE --proto IMAGE --mode media|raw [--speech] --out FOLDER [--log FILE]"); ++i;
                    if (a[i - 1] == "--retail") j.Retail = v; else if (a[i - 1] == "--proto") j.Proto = v; else if (a[i - 1] == "--out") j.Out = Path.GetFullPath(v); else if (a[i - 1] == "--log") logf = v;
                    else if (a[i - 1] == "--mode" && (v == "media" || v == "raw")) j.Mode = v == "raw" ? ProtoMode.Raw : ProtoMode.Media; else throw new StopException("Not known: " + a[i - 1] + " " + v);
                }
                if (look) { rc = 0; if (j.Retail != null) { Verdict v = Check.Look(j.Retail, false); say((v.Ok ? "OK  " : "NO  ") + v.Text); if (!v.Ok) rc = 1; } if (j.Proto != null) { Verdict v = Check.Look(j.Proto, true); say((v.Ok ? "OK  " : "NO  ") + v.Text); if (!v.Ok) rc = 1; } }
                else { if (j.Out == null) throw new StopException("--out is missing."); if (j.Proto == null) j.Mode = ProtoMode.None; j.Log = say; j.Run(); rc = 0; }
            }
            catch (StopException e) { say("STOP: " + e.Message); }
            catch (Exception e) { say("STOP: " + e.GetType().Name + ": " + e.Message); }
            if (logf != null) File.WriteAllText(logf, all.ToString());
            return rc;
        }
    }
}
