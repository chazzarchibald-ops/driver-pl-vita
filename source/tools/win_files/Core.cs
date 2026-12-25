// Core.cs (Port 12-24) - DPL Vita Files: reads the player's own disc images (retail, prototype) and lays out the files for the Vita. No game content is in this program and it downloads nothing.
// C# 5 / .NET Framework 4 (part of Windows 10 and 11). Every number read from an image is bounds-checked: only known file names are taken from it and no name from it becomes a path on the PC.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Security.Cryptography;
using System.Text;
using System.Threading;

namespace DplVitaFiles
{
    public class StopException : Exception { public StopException(string m) : base(m) { } }

    public struct Known { public string Name, Sha; public long Size; public Known(string n, long s, string h) { Name = n; Size = s; Sha = h; } }

    public static class Facts
    {
        public const string RetailName = "Driver: Parallel Lines, Xbox retail (USA, Europe) (En,Fr,De,Es,It), program dated February 15, 2006";
        public const string ProtoName = "Driver: Parallel Lines, Xbox prototype of January 6, 2006, 14:38";
        public const uint TitleId = 0x4947007F;
        public static readonly Known[] Retail = {
            new Known("default.xbe", 3293184, "1eb2e9c8d6d39e2ce749f560123bae30e818756aac0b6abdbd9e63e34100966e"),
            new Known("driver4.img", 22528, "4b9ffb2a1b86716395576a7d0fe143c9bc93a1cd949819572aa531f64d8cd147"),
            new Known("driver4.L00", 927989760, "9ab016e207450f8d32cd4b244acc2acc612591cce6ea61771e4563b4996e4a2d"),
            new Known("driver4.L01", 471859200, "d5f32615bf42e6596960c09b1a9abf837184114d34dea3e4312403aaf8594927"),
            new Known("driver4.L02", 299892736, "900dad1e11d7050fd5fb62f50e64a7b5fae269c37f632c031da273dace0d3b9b"),
            new Known("driver4.L03", 317718528, "bd196d20be2cc332b6fc86a5dbea73f619365774dedc26e17a7d21aed63e7594"),
            new Known("driver4.L04", 307232768, "7829a6a04a459a2a02936e1ca45ab8c827e6099b52bf3206f7b7d4197ae8a4cc"),
            new Known("driver4.L05", 304087040, "6f3d1c9bfa7d70245646e29b5e316333b94a980a0d4e3477ae8007a76c0198fe"),
            new Known("driver4.L06", 299892736, "c0c45de5ebdcbbdfd35307e459dcdbc1d6dd12547bd5dfdd853b2b9b442dbfbd"),
            new Known("driver4.L07", 321912832, "1b469a4b470e94c11de78146460d78fd426db0f3da8bef13bca72491a1fdae2f"),
            new Known("driver4.L08", 183500800, "3b30580f46a840898a997c12220dd0fbbc08366ea2a885bdaf5ad17f025b6473") };
        public static readonly Known[] Proto = {
            new Known("default.xbe", 3256320, "195c308a6d2405fd52a59a5440d4fc5325a93c81de6ebce096f21f5d1a035e39"),
            new Known("driver4.img", 16384, "c3e78e2bd7c410f9f7c7d450c7ae268dacb086570a9ad570cb3783060d90a808"),
            new Known("driver4.L00", 1017118720, "c1891262c9741ec1845222b3867e8fefd8aea744e36d59531d2b301f45cbf8af"),
            new Known("driver4.L01", 314572800, "1d12d4694f6a8bd94a506ce866de1b1b8f0e53cea6d81bfe3ba49e71dffc2643"),
            new Known("driver4.L02", 309329920, "7c63eb6007e1b877f39b5f836275fdb4ea2df9dba3d9445f7a0cda382e0930c0"),
            new Known("driver4.L03", 299892736, "97ddd77ef7e59f65a18e0426d9a14ba320545b5070a3d0550d3fe6b86885be0b"),
            new Known("driver4.L04", 305135616, "d0c25b9d26975563c147fff8a89a8557f8ea9c84859fac33a5b2cf1f97ac7f73"),
            new Known("driver4.L05", 304087040, "418043d24c2424301162406b9b9841fd9e5f1faa3f9f9e674ace3dc5023b5fd3"),
            new Known("driver4.L06", 316669952, "c9690143d8b8fb61c496743424b694644b86d649a91e6b4e133a3fb4843aa799"),
            new Known("driver4.L07", 312475648, "eb98f08bdd1dfacd34cfb2129ece1e75cf2e120959f8b6052040a0b3a0a6d648") };
        // the small lists the port reads beside the prototype's files (ours: names, places and lengths)
        public static readonly string[] Lists = { "mapping_music.tsv", "mapping_fmv.tsv", "list_music.tsv", "list_fmv.tsv", "list_combined_music.tsv", "cut_tracks.tsv" };

        public static byte[] Res(string name)
        {
            using (Stream s = Assembly.GetExecutingAssembly().GetManifestResourceStream(name))
            {
                if (s == null) throw new StopException("This copy of the program is damaged (" + name + " is missing). Please download it again.");
                MemoryStream m = new MemoryStream(); s.CopyTo(m); return m.ToArray();
            }
        }
        public static List<Loose> LooseList()
        {
            List<Loose> r = new List<Loose>(); string[] l = Encoding.ASCII.GetString(Res("loose.tsv")).Split('\n');
            for (int i = 1; i < l.Length; ++i)
            {
                string[] c = l[i].Split('\t'); if (c.Length < 6) continue;
                Loose x = new Loose(); x.Archive = c[0]; x.Offset = long.Parse(c[1].Substring(2), NumberStyles.HexNumber); x.Size = long.Parse(c[2]); x.Sha1 = c[3]; x.Group = c[4]; x.File = c[5].Trim(); r.Add(x);
            }
            return r;
        }
    }
    public class Loose { public string Archive, Sha1, Group, File; public long Offset, Size; }

    // ---- where the files come from: a disc image (XDVDFS), or a folder with the disc's files -------------------------------------------------
    public abstract class Source : IDisposable
    {
        public abstract long Size(string name);                                 // -1: no such file
        public abstract Stream Open(string name);
        public virtual void Dispose() { }

        public static Source From(string path)
        {
            if (Directory.Exists(path)) return new FolderSource(path);
            if (!File.Exists(path)) throw new StopException("There is no file \"" + path + "\".");
            string e = Path.GetExtension(path).ToLowerInvariant();
            if (e == ".7z" || e == ".zip" || e == ".rar") throw new StopException("This is a packed file (" + e + "). Unpack it first, then pick the disc image inside it.");
            if (e == ".cue") path = CueTarget(path);
            if (e == ".xbe") return new FolderSource(Path.GetDirectoryName(Path.GetFullPath(path)));
            return new ImageSource(path);
        }
        static string CueTarget(string cue)
        {
            foreach (string l in File.ReadAllLines(cue))
            {
                string t = l.Trim(); if (!t.StartsWith("FILE ", StringComparison.OrdinalIgnoreCase)) continue;
                int a = t.IndexOf('"'), b = t.LastIndexOf('"'); if (a < 0 || b <= a) break;
                string p = Path.Combine(Path.GetDirectoryName(Path.GetFullPath(cue)), Path.GetFileName(t.Substring(a + 1, b - a - 1)));
                if (File.Exists(p)) return p;
                throw new StopException("The .cue file names \"" + Path.GetFileName(p) + "\", which is not beside it.");
            }
            throw new StopException("This .cue file names no disc image. Pick the .bin or .iso file itself.");
        }
    }
    public class FolderSource : Source
    {
        readonly string dir;
        public FolderSource(string d) { dir = d; }
        string Find(string name)
        {
            try { foreach (string f in Directory.GetFiles(dir)) if (string.Equals(Path.GetFileName(f), name, StringComparison.OrdinalIgnoreCase)) return f; }
            catch (UnauthorizedAccessException) { }
            return null;
        }
        public override long Size(string name) { string f = Find(name); return f == null ? -1 : new FileInfo(f).Length; }
        public override Stream Open(string name)
        {
            string f = Find(name); if (f == null) throw new StopException(name + " is not in the folder " + dir + ".");
            return new FileStream(f, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 16);
        }
    }
    public class ImageSource : Source
    {
        const int SEC = 2048;
        static readonly long[] Bases = { 0, 0x18300000, 0xFD90000, 0x2080000 };  // a plain image, then the game partition in a full copy of the disc
        readonly string path; readonly long len, bas; readonly Dictionary<string, long[]> files = new Dictionary<string, long[]>(StringComparer.OrdinalIgnoreCase);
        public ImageSource(string p)
        {
            path = p; bas = -1;
            using (FileStream f = Raw())
            {
                len = f.Length; byte[] h = new byte[SEC];
                foreach (long b in Bases)
                    if (b + 0x10000 + SEC <= len && Read(f, b + 0x10000, h, SEC) && Encoding.ASCII.GetString(h, 0, 20) == "MICROSOFT*XBOX*MEDIA") { bas = b; break; }
                if (bas < 0)
                {
                    byte[] s = new byte[12]; if (len >= 12 && Read(f, 0, s, 12) && s[0] == 0 && s[1] == 0xFF && s[10] == 0xFF && s[11] == 0)
                        throw new StopException("This image has raw 2352-byte sectors, which this program can't read. Convert it to a normal .iso first.");
                    throw new StopException("This is not an Xbox disc image (no Xbox file system in it).");
                }
                Walk(f, BitConverter.ToUInt32(h, 20), BitConverter.ToUInt32(h, 24));
            }
            if (files.Count == 0) throw new StopException("The file list of this disc image is empty or damaged.");
        }
        FileStream Raw() { return new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 16); }
        static bool Read(Stream f, long at, byte[] b, int n) { f.Position = at; int g = 0; while (g < n) { int r = f.Read(b, g, n - g); if (r <= 0) return false; g += r; } return true; }
        void Walk(FileStream f, uint sector, uint size)                          // the root folder only: the game has no others. A binary tree of entries; offsets count 4 bytes.
        {
            if (size == 0 || size > (4u << 20) || bas + (long)sector * SEC + size > len) throw new StopException("The file list of this disc image is damaged.");
            byte[] d = new byte[size]; if (!Read(f, bas + (long)sector * SEC, d, d.Length)) throw new StopException("The disc image could not be read.");
            Stack<int> todo = new Stack<int>(); HashSet<int> seen = new HashSet<int>(); todo.Push(0);
            while (todo.Count > 0)
            {
                int o = todo.Pop(); if (!seen.Add(o) || (long)o * 4 + 14 > d.Length) continue;
                int a = o * 4, l = BitConverter.ToUInt16(d, a), r = BitConverter.ToUInt16(d, a + 2); if (l == 0xFFFF) continue;
                uint s = BitConverter.ToUInt32(d, a + 4), z = BitConverter.ToUInt32(d, a + 8); int n = d[a + 13];
                if (a + 14 + n <= d.Length && (d[a + 12] & 0x10) == 0) files[Encoding.ASCII.GetString(d, a + 14, n)] = new long[] { bas + (long)s * SEC, z };
                if (l != 0) todo.Push(l); if (r != 0) todo.Push(r);
            }
        }
        public override long Size(string name) { long[] e; return files.TryGetValue(name, out e) ? e[1] : -1; }
        public override Stream Open(string name)
        {
            long[] e; if (!files.TryGetValue(name, out e)) throw new StopException(name + " is not on this disc image.");
            if (e[0] + e[1] > len) throw new StopException("The disc image is cut off: " + name + " is not complete in it.");
            return new Part(Raw(), e[0], e[1]);
        }
    }
    public class Part : Stream                                                  // a part of a file, read only
    {
        readonly Stream f; readonly long at, n; long pos;
        public Part(Stream s, long a, long len) { f = s; at = a; n = len; }
        public override int Read(byte[] b, int o, int c) { long left = n - pos; if (left <= 0) return 0; if (c > left) c = (int)left; f.Position = at + pos; int r = f.Read(b, o, c); pos += r; return r; }
        public override bool CanRead { get { return true; } } public override bool CanSeek { get { return true; } } public override bool CanWrite { get { return false; } }
        public override long Length { get { return n; } } public override long Position { get { return pos; } set { if (value < 0) throw new IOException(); pos = value; } }
        public override long Seek(long o, SeekOrigin w) { Position = w == SeekOrigin.Begin ? o : w == SeekOrigin.Current ? pos + o : n + o; return pos; }
        public override void Flush() { } public override void SetLength(long v) { throw new NotSupportedException(); } public override void Write(byte[] b, int o, int c) { throw new NotSupportedException(); }
        protected override void Dispose(bool d) { if (d) f.Dispose(); base.Dispose(d); }
    }

    // ---- which version is it? ------------------------------------------------------------------------------------------------------------------
    public class Verdict { public bool Ok; public string Text; }
    public static class Check
    {
        public static string Hex(byte[] h) { StringBuilder s = new StringBuilder(); foreach (byte b in h) s.Append(b.ToString("x2")); return s.ToString(); }
        public static Verdict Look(string path, bool proto)
        {
            Verdict v = new Verdict();
            try
            {
                using (Source s = Source.From(path))
                {
                    long z = s.Size("default.xbe");
                    if (z < 0) { v.Text = "This has no default.xbe: it is not an Xbox game disc."; return v; }
                    if (z > (64 << 20)) { v.Text = "Its default.xbe is too large to be this game's."; return v; }
                    byte[] x = new byte[z]; using (Stream f = s.Open("default.xbe")) { int g = 0; while (g < x.Length) { int r = f.Read(x, g, x.Length - g); if (r <= 0) throw new StopException("The disc image is cut off."); g += r; } }
                    string h; using (SHA256 a = SHA256.Create()) h = Hex(a.ComputeHash(x));
                    Known[] want = proto ? Facts.Proto : Facts.Retail, other = proto ? Facts.Retail : Facts.Proto;
                    if (h == other[0].Sha) { v.Text = proto ? "This is the retail game. It goes in the first box; this one is for the prototype." : "This is the prototype. It goes in the second box; this one is for the retail game."; return v; }
                    if (h != want[0].Sha) { v.Text = "Not the right version. " + About(x) + " Needed: " + (proto ? Facts.ProtoName : Facts.RetailName) + "."; return v; }
                    foreach (Known k in want)
                    {
                        long q = s.Size(k.Name);
                        if (q != k.Size) { v.Text = "The right version, but " + k.Name + (q < 0 ? " is missing" : " has the wrong size") + ": this copy is damaged or was changed."; return v; }
                    }
                    v.Ok = true; v.Text = "Right version: " + (proto ? Facts.ProtoName : Facts.RetailName) + "."; return v;
                }
            }
            catch (StopException e) { v.Text = e.Message; }
            catch (IOException e) { v.Text = "It could not be read: " + e.Message; }
            catch (UnauthorizedAccessException e) { v.Text = "It could not be read: " + e.Message; }
            return v;
        }
        static string About(byte[] x)                                           // an XBE's own title and dates
        {
            try
            {
                if (x.Length < 0x178 || Encoding.ASCII.GetString(x, 0, 4) != "XBEH") return "Its default.xbe is not an Xbox program.";
                uint b = BitConverter.ToUInt32(x, 0x104), t = BitConverter.ToUInt32(x, 0x114), c = BitConverter.ToUInt32(x, 0x118);
                if (c < b || (long)(c - b) + 0xB0 > x.Length) return "Its default.xbe is damaged.";
                int o = (int)(c - b); string n = Encoding.Unicode.GetString(x, o + 12, 80); int e = n.IndexOf('\0'); if (e >= 0) n = n.Substring(0, e);
                StringBuilder clean = new StringBuilder(); foreach (char ch in n) if (!char.IsControl(ch)) clean.Append(ch);
                string d = new DateTime(1970, 1, 1).AddSeconds(t).ToString("MMMM d, yyyy, HH:mm", CultureInfo.InvariantCulture);
                if (BitConverter.ToUInt32(x, o + 8) != Facts.TitleId) return clean.Length == 0 ? "This is another program." : "This is another game: \"" + clean + "\".";
                return d.StartsWith("February 15, 2006, 13:27") || d.StartsWith("January 6, 2006, 14:38") ? "This is Driver: Parallel Lines, but its default.xbe was changed (patched)." : "This is Driver: Parallel Lines, but its program is dated " + d + ".";
            }
            catch (ArgumentException) { return "Its default.xbe is damaged."; }
        }
    }

    // ---- making the files ----------------------------------------------------------------------------------------------------------------------
    public enum ProtoMode { None, Media, Raw }
    public class Job
    {
        public string Retail, Proto, Out; public ProtoMode Mode; public bool Speech;
        public Action<string> Log = delegate { }; public Action<long, long, string> Progress = delegate { };   // done, all, what
        volatile bool stop; long done, all; public void Cancel() { stop = true; }
        const string PART = ".part";

        public string Root { get { return Path.Combine(Out, "DPLVita"); } }
        public static long Need(bool retail, ProtoMode m, bool speech)
        {
            long n = 0;
            if (retail) foreach (Known k in Facts.Retail) n += k.Size;
            if (m == ProtoMode.Raw) foreach (Known k in Facts.Proto) if (k.Name != "default.xbe") n += k.Size;
            if (m == ProtoMode.Media) foreach (Loose l in Facts.LooseList()) if (speech || l.Group != "speech") n += l.Size;
            return n;
        }
        public void Run()
        {
            if (Retail == null && (Proto == null || Mode == ProtoMode.None)) throw new StopException("Pick at least one disc image first.");
            foreach (bool p in new bool[] { false, true })
            {
                string f = p ? (Mode == ProtoMode.None ? null : Proto) : Retail; if (f == null) continue;
                Verdict v = Check.Look(f, p); Log((p ? "Prototype: " : "Retail: ") + v.Text); if (!v.Ok) throw new StopException((p ? "The prototype image can't be used. " : "The retail image can't be used. ") + v.Text);
            }
            all = Need(Retail != null, Proto == null ? ProtoMode.None : Mode, Speech); done = 0;
            Directory.CreateDirectory(Root); Room();
            if (Retail != null) using (Source s = Source.From(Retail)) foreach (Known k in Facts.Retail) CopyWhole(s, k, Path.Combine(Root, "game", k.Name));
            if (Proto != null && Mode != ProtoMode.None)
            {
                string d = Path.Combine(Root, "proto");
                using (Source s = Source.From(Proto))
                {
                    if (Mode == ProtoMode.Raw) { foreach (Known k in Facts.Proto) if (k.Name != "default.xbe") CopyWhole(s, k, Path.Combine(d, k.Name)); }
                    else Media(s, d);
                }
                Directory.CreateDirectory(d); foreach (string l in Facts.Lists) File.WriteAllBytes(Path.Combine(d, l), Facts.Res(l)); Log("Wrote the " + Facts.Lists.Length + " lists the port reads.");
            }
            Progress(all, all, "Done");
            Log("Done. Everything was checked. Copy the folder \"DPLVita\" to ux0:data/ on the Vita.");
        }
        void Room()
        {
            long have = 0; foreach (string d in new string[] { "game", "proto" }) { string p = Path.Combine(Root, d); if (Directory.Exists(p)) foreach (FileInfo f in new DirectoryInfo(p).GetFiles("*", SearchOption.AllDirectories)) have += f.Length; }
            long free; try { free = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(Out))).AvailableFreeSpace; } catch (ArgumentException) { return; } catch (IOException) { return; }   // (a network folder: not known)
            if (free + have < all + (64L << 20)) throw new StopException("Not enough free space there: " + Gb(all) + " are needed, " + Gb(free) + " are free.");
        }
        public static string Gb(long n) { return (n / 1073741824.0).ToString("0.0", CultureInfo.InvariantCulture) + " GB"; }
        void Tick(int n, string what) { done += n; Progress(done, all, what); if (stop) throw new OperationCanceledException(); }
        static void Fill(Stream f, byte[] b, int n, string what) { int g = 0; while (g < n) { int r = f.Read(b, g, n - g); if (r <= 0) throw new StopException("The disc image ends too early (" + what + ")."); g += r; } }

        // One file: read, hashed while it is written to NAME.part, renamed only when it is right. A right one from an earlier run stays.
        void CopyWhole(Source s, Known k, string to)
        {
            using (SHA256 h = SHA256.Create()) One(delegate { return s.Open(k.Name); }, 0, k.Size, h, k.Sha, to, k.Name);
        }
        void Media(Source s, string d)
        {
            Dictionary<string, Stream> open = new Dictionary<string, Stream>(); StringBuilder idx = new StringBuilder("archive\toffset\tsize\tfile\n"); int n = 0;
            try
            {
                foreach (Loose l in Facts.LooseList())
                {
                    if (!Speech && l.Group == "speech" && !File.Exists(Path.Combine(d, l.File.Replace('/', Path.DirectorySeparatorChar)))) continue;   // (those of an earlier run stay in the list)
                    Loose x = l;
                    using (SHA1 h = SHA1.Create()) One(delegate { Stream f; if (!open.TryGetValue(x.Archive, out f)) open[x.Archive] = f = s.Open("driver4." + x.Archive); return f; }, l.Offset, l.Size, h, l.Sha1, Path.Combine(d, l.File.Replace('/', Path.DirectorySeparatorChar)), l.File);
                    idx.Append(l.Archive + "\t0x" + l.Offset.ToString("X") + "\t" + l.Size + "\t" + l.File + "\n"); ++n;
                }
            }
            finally { foreach (Stream f in open.Values) f.Dispose(); }
            File.WriteAllText(Path.Combine(d, "files.tsv"), idx.ToString(), new ASCIIEncoding()); Log("Took " + n + " videos and music tracks out of the prototype.");
        }
        void One(Func<Stream> open, long at, long size, HashAlgorithm h, string want, string to, string what)
        {
            byte[] b = new byte[4 << 20]; Directory.CreateDirectory(Path.GetDirectoryName(to));
            if (File.Exists(to) && new FileInfo(to).Length == size)
            {
                long left0 = size; long was = done; bool same;
                using (FileStream f = File.OpenRead(to)) { while (left0 > 0) { int n = (int)Math.Min(left0, b.Length); Fill(f, b, n, what); h.TransformBlock(b, 0, n, null, 0); left0 -= n; Tick(n, "Checking " + what); } }
                h.TransformFinalBlock(b, 0, 0); same = Check.Hex(h.Hash) == want;
                if (same) { if (size > (1 << 20) * 100L) Log(what + ": already there and right."); return; }
                done = was; h.Initialize();
            }
            string part = to + PART; long left = size;
            Stream s = open(); bool own = at == 0 && size == s.Length;                  // a whole file's stream is ours to close; an archive's stays open for the next track
            try
            {
                if (at + size > s.Length) throw new StopException("The disc image is damaged (" + what + ")."); s.Position = at;
                using (FileStream o = new FileStream(part, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 16))
                    while (left > 0) { int n = (int)Math.Min(left, b.Length); Fill(s, b, n, what); h.TransformBlock(b, 0, n, null, 0); o.Write(b, 0, n); left -= n; Tick(n, "Copying " + what); }
                h.TransformFinalBlock(b, 0, 0);
                if (Check.Hex(h.Hash) != want) throw new StopException("The disc image is damaged or was changed: " + what + " is not as it should be.");
                if (File.Exists(to)) File.Delete(to); File.Move(part, to);
                if (size > (1 << 20) * 100L) Log(what + ": copied and checked.");
            }
            finally { if (own) s.Dispose(); try { if (File.Exists(part)) File.Delete(part); } catch (IOException) { } }
        }
    }
}
