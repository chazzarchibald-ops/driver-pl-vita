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
        readonly TextBox path = new TextBox(); readonly Label verdict = new Label(); readonly Button pick = new Button(), folder = new Button(), clear = new Button(); int ask;
        public DiscBox(bool proto, string title, string need)
        {
            Proto = proto; AllowDrop = true; BackColor = Color.White; BorderStyle = BorderStyle.FixedSingle; Size = new Size(720, 128);
            Label t = new Label(), n = new Label(); t.Text = title; t.Font = new Font("Segoe UI Semibold", 11F); t.SetBounds(12, 8, 690, 22);
            n.Text = need; n.ForeColor = Color.FromArgb(80, 80, 80); n.SetBounds(12, 31, 690, 19);
            path.ReadOnly = true; path.BackColor = Color.White; path.SetBounds(14, 55, 434, 25); path.AccessibleName = title;
            pick.Text = "Choose image..."; pick.SetBounds(456, 53, 112, 28); folder.Text = "Folder..."; folder.SetBounds(572, 53, 74, 28); clear.Text = "Clear"; clear.SetBounds(650, 53, 56, 28); clear.Enabled = false;
            verdict.SetBounds(12, 86, 694, 38); verdict.Text = "Nothing chosen yet."; verdict.ForeColor = Color.Gray;
            Controls.AddRange(new Control[] { t, n, path, pick, folder, clear, verdict });
            pick.Click += delegate
            {
                using (OpenFileDialog d = new OpenFileDialog()) { d.Title = title; d.Filter = "Xbox disc image (*.iso;*.xiso;*.bin;*.cue)|*.iso;*.xiso;*.bin;*.cue|All files (*.*)|*.*"; if (d.ShowDialog(FindForm()) == DialogResult.OK) Take(d.FileName); }
            };
            folder.Click += delegate
            {
                using (FolderBrowserDialog d = new FolderBrowserDialog()) { d.Description = "The folder with this disc's files (default.xbe, driver4.img, driver4.L00 ...)"; d.ShowNewFolderButton = false; if (d.ShowDialog(FindForm()) == DialogResult.OK) Take(d.SelectedPath); }
            };
            clear.Click += delegate { ++ask; Picked = null; Ok = false; path.Text = ""; clear.Enabled = false; Say("Nothing chosen yet.", Color.Gray); Changed(); };
            DragEnter += delegate(object s, DragEventArgs e) { if (e.Data.GetDataPresent(DataFormats.FileDrop)) e.Effect = DragDropEffects.Copy; };
            DragDrop += delegate(object s, DragEventArgs e) { string[] f = e.Data.GetData(DataFormats.FileDrop) as string[]; if (f != null && f.Length > 0) Take(f[0]); };
        }
        void Say(string t, Color c) { verdict.Text = t; verdict.ForeColor = c; }
        void Take(string p)
        {
            int me = ++ask; Picked = p; Ok = false; path.Text = p; clear.Enabled = true; Say("Looking at it...", Color.Gray); Changed();
            ThreadPool.QueueUserWorkItem(delegate
            {
                Verdict v = Check.Look(p, Proto);
                try { BeginInvoke((Action)delegate { if (me != ask) return; Ok = v.Ok; Say(v.Text, v.Ok ? Color.FromArgb(16, 110, 40) : Color.FromArgb(180, 30, 20)); Changed(); }); } catch (InvalidOperationException) { }
            });
        }
    }

    public class MainForm : Form
    {
        readonly DiscBox retail, proto; readonly RadioButton media = new RadioButton(), raw = new RadioButton(); readonly CheckBox speech = new CheckBox();
        readonly TextBox to = new TextBox(), log = new TextBox(); readonly Button browse = new Button(), go = new Button(), show = new Button(); readonly ProgressBar bar = new ProgressBar(); readonly Label need = new Label(), now = new Label();
        Job job; long last; DateTime t0;
        public MainForm()
        {
            Text = "DPL Vita Files"; Font = new Font("Segoe UI", 9F); BackColor = Color.FromArgb(243, 244, 246); FormBorderStyle = FormBorderStyle.FixedSingle; MaximizeBox = false; StartPosition = FormStartPosition.CenterScreen;
            AutoScaleDimensions = new SizeF(96F, 96F); AutoScaleMode = AutoScaleMode.Dpi; ClientSize = new Size(752, 716);
            Label head = new Label(), sub = new Label(); head.Text = "Driver: Parallel Lines for PS Vita - game files"; head.Font = new Font("Segoe UI Semibold", 15F); head.SetBounds(14, 10, 720, 32);
            sub.Text = "Makes the DPLVita folder from your own disc images. This program contains no game files and downloads nothing."; sub.ForeColor = Color.FromArgb(80, 80, 80); sub.SetBounds(16, 43, 720, 20);
            retail = new DiscBox(false, "1.  Retail game (needed to play)", "Xbox, USA / Europe (English, French, German, Spanish, Italian), program dated February 15, 2006"); retail.Location = new Point(16, 70);
            proto = new DiscBox(true, "2.  Prototype (optional: its own videos, music and spoken lines)", "Xbox prototype of January 6, 2006, 14:38"); proto.Location = new Point(16, 206);
            Panel what = new Panel(); what.BackColor = Color.White; what.BorderStyle = BorderStyle.FixedSingle; what.SetBounds(16, 342, 720, 82);
            media.Text = "Only its videos and music, as separate files (" + Job.Gb(Job.Need(false, ProtoMode.Media, false)) + ")"; media.Checked = true; media.SetBounds(12, 7, 460, 22);
            speech.Text = "also its spoken lines (8 MB)"; speech.Checked = true; speech.SetBounds(476, 7, 236, 22);
            raw.Text = "The prototype's own disc files, unchanged (" + Job.Gb(Job.Need(false, ProtoMode.Raw, false)) + ")"; raw.SetBounds(12, 30, 460, 22);
            Label same = new Label(); same.Text = "The port plays the same videos, music and spoken lines from either one. Menu rows: VIDEOS, MUSIC, DIALOGUE."; same.ForeColor = Color.FromArgb(80, 80, 80); same.SetBounds(12, 55, 690, 20); what.Controls.AddRange(new Control[] { media, speech, raw, same });
            Label tl = new Label(); tl.Text = "3.  Make the DPLVita folder in:"; tl.Font = new Font("Segoe UI Semibold", 11F); tl.SetBounds(16, 434, 300, 22);
            to.SetBounds(18, 460, 600, 25); to.Text = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "DPL Vita"); to.AccessibleName = "Output folder"; browse.Text = "Browse..."; browse.SetBounds(626, 458, 110, 28);
            need.ForeColor = Color.FromArgb(80, 80, 80); need.SetBounds(16, 490, 480, 20);
            go.Text = "Make the files"; go.Font = new Font("Segoe UI Semibold", 10F); go.SetBounds(586, 492, 150, 34); bar.SetBounds(18, 534, 718, 18); bar.Maximum = 1000; now.SetBounds(16, 512, 560, 19);
            log.Multiline = true; log.ReadOnly = true; log.ScrollBars = ScrollBars.Vertical; log.BackColor = Color.White; log.SetBounds(18, 562, 718, 108); log.AccessibleName = "Messages";
            show.Text = "Open the folder"; show.Enabled = false; show.SetBounds(586, 678, 150, 28);
            Label end = new Label(); end.Text = "Then copy the folder DPLVita to ux0:data/ on the Vita (USB or FTP)."; end.ForeColor = Color.FromArgb(80, 80, 80); end.SetBounds(16, 683, 560, 20);
            Controls.AddRange(new Control[] { head, sub, retail, proto, what, tl, to, browse, need, go, now, bar, log, show, end });
            retail.Changed += Fresh; proto.Changed += Fresh; media.CheckedChanged += delegate { Fresh(); }; speech.CheckedChanged += delegate { Fresh(); }; to.TextChanged += delegate { Fresh(); };
            browse.Click += delegate { using (FolderBrowserDialog d = new FolderBrowserDialog()) { d.Description = "Where to make the DPLVita folder (or the Vita card's \"data\" folder)"; if (d.ShowDialog(this) == DialogResult.OK) to.Text = d.SelectedPath; } };
            go.Click += delegate { if (job == null) Start(); else { go.Enabled = false; job.Cancel(); } };
            show.Click += delegate { try { System.Diagnostics.Process.Start("explorer.exe", "\"" + Path.Combine(Path.GetFullPath(to.Text), "DPLVita") + "\""); } catch (Exception e) { Say(e.Message); } };
            FormClosing += delegate(object s, FormClosingEventArgs e) { if (job != null) { e.Cancel = true; Say("Still working. Press Stop first."); } };
            Load += delegate { Rectangle w = Screen.FromControl(this).WorkingArea; if (Height > w.Height) { AutoScroll = true; FormBorderStyle = FormBorderStyle.Sizable; Width += SystemInformation.VerticalScrollBarWidth; Height = w.Height; Top = w.Top; } };   // a small screen
            Fresh();
        }
        ProtoMode Mode { get { return raw.Checked ? ProtoMode.Raw : ProtoMode.Media; } }
        void Fresh()
        {
            bool bad = (retail.Picked != null && !retail.Ok) || (proto.Picked != null && !proto.Ok), any = retail.Ok || proto.Ok; speech.Enabled = media.Checked;
            need.Text = !any ? "" : "Space needed: " + Job.Gb(Job.Need(retail.Ok, proto.Ok ? Mode : ProtoMode.None, speech.Checked)) + (retail.Ok ? "" : "   (prototype files only)");
            if (job == null) go.Enabled = any && !bad && to.Text.Trim().Length > 0;
        }
        void Say(string s) { log.AppendText(s + Environment.NewLine); }
        void Lock(bool busy) { foreach (Control c in new Control[] { retail, proto, media, raw, speech, to, browse }) c.Enabled = !busy; go.Text = busy ? "Stop" : "Make the files"; if (!busy) Fresh(); }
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
                BeginInvoke((Action)delegate { bar.Value = (int)Math.Min(1000, p); now.Text = w + left; });
            };
            Thread t = new Thread(delegate()
            {
                string end = null; bool ok = false;
                try { j.Run(); ok = true; }
                catch (OperationCanceledException) { end = "Stopped. Files already finished stay; the next run goes on from there."; }
                catch (StopException e) { end = e.Message; }
                catch (Exception e) { end = "It did not work: " + e.Message; }
                BeginInvoke((Action)delegate { job = null; if (end != null) Say(end); now.Text = ok ? "Done." : "Not finished."; if (!ok) bar.Value = 0; show.Enabled = ok; Lock(false); });
            }); t.IsBackground = true; t.Start();
        }
    }

    public static class Program
    {
        [DllImport("kernel32.dll")] static extern bool AttachConsole(int pid);
        [STAThread]
        public static int Main(string[] a)
        {
            if (a.Length == 0) { Application.EnableVisualStyles(); Application.SetCompatibleTextRenderingDefault(false); Application.Run(new MainForm()); return 0; }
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
