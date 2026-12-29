using System;
using System.ComponentModel;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.IO;
using System.Runtime.InteropServices;

internal static class Icons
{
    private static readonly int[] Sizes = { 16, 20, 24, 32, 40, 48, 64, 128, 256 };

    // Two interlocked cuts in the B stay legible at taskbar size.
    public static Bitmap Mark()
    {
        Bitmap result = new Bitmap(512, 512);
        using (Graphics g = Graphics.FromImage(result))
        using (SolidBrush ink = new SolidBrush(Color.FromArgb(145, 16, 20)))
        using (SolidBrush red = new SolidBrush(Color.FromArgb(221, 29, 33)))
        using (SolidBrush white = new SolidBrush(Color.White))
        {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.ScaleTransform(2, 2);
            g.FillPolygon(ink, new Point[] { new Point(65,16), new Point(191,16), new Point(248,73),
                new Point(248,192), new Point(192,248), new Point(64,248), new Point(8,192), new Point(8,73) });
            g.FillPolygon(red, new Point[] { new Point(65,8), new Point(191,8), new Point(248,65),
                new Point(248,180), new Point(191,237), new Point(65,237), new Point(8,180), new Point(8,65) });
            using (GraphicsPath b = new GraphicsPath(FillMode.Alternate))
            {
                b.AddPolygon(new Point[] { new Point(82,43), new Point(187,43), new Point(210,68),
                    new Point(200,107), new Point(177,123), new Point(192,140), new Point(182,181),
                    new Point(155,202), new Point(45,202) });
                b.AddPolygon(new Point[] { new Point(118,76), new Point(164,76),
                    new Point(156,105), new Point(110,105) });
                b.AddPolygon(new Point[] { new Point(104,137), new Point(149,137),
                    new Point(140,168), new Point(95,168) });
                g.FillPath(white,b);
            }
        }
        return result;
    }

    public static Bitmap Open(string path)
    {
        var file = new FileInfo(path);
        if (file.Length > 16 * 1024 * 1024) throw new ArgumentException("图标文件大小请控制在 16 MB 以内。");
        if (file.Extension.Equals(".ico", StringComparison.OrdinalIgnoreCase))
            using (Icon icon = new Icon(path, 256, 256)) return icon.ToBitmap();
        using (Image image = Image.FromFile(path))
        {
            if ((long)image.Width * image.Height > 16777216)
                throw new ArgumentException("图片太大了，请缩小到 4096 × 4096 以内。");
            return Fit(image, 512);
        }
    }

    private static Bitmap Fit(Image source, int side)
    {
        Bitmap result = new Bitmap(side, side, PixelFormat.Format32bppArgb);
        using (Graphics g = Graphics.FromImage(result))
        using (ImageAttributes options = new ImageAttributes())
        {
            g.InterpolationMode = InterpolationMode.HighQualityBicubic;
            g.PixelOffsetMode = PixelOffsetMode.HighQuality;
            options.SetWrapMode(WrapMode.TileFlipXY);
            double ratio = (double)side / Math.Max(source.Width, source.Height);
            int w = Math.Max(1, (int)Math.Round(source.Width * ratio));
            int h = Math.Max(1, (int)Math.Round(source.Height * ratio));
            g.DrawImage(source, new Rectangle((side-w)/2, (side-h)/2, w, h), 0, 0,
                        source.Width, source.Height, GraphicsUnit.Pixel, options);
        }
        return result;
    }

    // Write a bottom-up BGRA DIB and its 1-bit transparency mask.
    // Smaller frames also work on shell surfaces without PNG icon support.
    private static byte[] Frame(Image source, int side)
    {
        using (Bitmap icon = Fit(source, side))
        using (MemoryStream buffer = new MemoryStream())
        using (BinaryWriter w = new BinaryWriter(buffer))
        {
            if (side == 256) icon.Save(buffer, ImageFormat.Png);
            else
            {
                int stride = (side + 31) / 32 * 4;
                byte[] mask = new byte[side * stride];
                w.Write(40); w.Write(side); w.Write(2*side); w.Write((short)1); w.Write((short)32);
                w.Write(0); w.Write(4*side*side); w.Write(0L); w.Write(0L);
                for (int row = 0; row < side; ++row)
                    for (int x = 0; x < side; ++x)
                    {
                        Color c = icon.GetPixel(x, side - row - 1);
                        w.Write(c.ToArgb());
                        if (c.A == 0) mask[row * stride + x / 8] |= (byte)(128 >> (x % 8));
                    }
                w.Write(mask);
            }
            return buffer.ToArray();
        }
    }

    public static byte[] Encode(Image source)
    {
        using (MemoryStream buffer = new MemoryStream())
        using (BinaryWriter w = new BinaryWriter(buffer))
        {
            w.Write((short)0); w.Write((short)1); w.Write((short)Sizes.Length);
            int offset = 6 + 16*Sizes.Length;
            foreach (int size in Sizes)
            {
                byte[] frame = Frame(source, size);
                w.Write((byte)(size % 256)); w.Write((byte)(size % 256)); w.Write((short)0);
                w.Write((short)1); w.Write((short)32); w.Write(frame.Length); w.Write(offset);
                long next = buffer.Position;
                buffer.Position = offset;
                w.Write(frame);
                buffer.Position = next;
                offset += frame.Length;
            }
            return buffer.ToArray();
        }
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr BeginUpdateResource(string path, bool deleteAll);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool UpdateResource(IntPtr h, IntPtr type, IntPtr id, ushort lang, byte[] data, uint length);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool EndUpdateResource(IntPtr h, bool discard);
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    private static extern void SHChangeNotify(int kind, uint flags, string path, IntPtr reserved);

    private static void Resource(IntPtr h, int type, int id, byte[] data)
    {
        if (!UpdateResource(h, (IntPtr)type, (IntPtr)id, 0, data, (uint)data.Length))
            throw new Win32Exception();
    }

    // Only the newly generated player copy is given an icon. The template,
    // input game and working converter never change.
    public static void CopyTemplate(string template, string destination)
    {
        // Avoid rewriting a live, unchanged player on an incremental import.
        if (File.Exists(destination) && new FileInfo(template).Length == new FileInfo(destination).Length)
        {
            using (var hash = System.Security.Cryptography.SHA256.Create())
            using (FileStream source = File.OpenRead(template), target = File.OpenRead(destination))
                if (Convert.ToBase64String(hash.ComputeHash(source)) == Convert.ToBase64String(hash.ComputeHash(target)))
                    return;
        }
        string temp = Path.Combine(Path.GetDirectoryName(destination), Guid.NewGuid().ToString("N") + ".tmp");
        try
        {
            File.Copy(template, temp);
            if (File.Exists(destination)) File.Replace(temp, destination, null);
            else File.Move(temp, destination);
            SHChangeNotify(0x2000, 5, destination, IntPtr.Zero);
        }
        finally { if (File.Exists(temp)) File.Delete(temp); }
    }

    public static void Install(string template, string destination, Image image)
    {
        byte[] ico = Encode(image);
        string temp = Path.Combine(Path.GetDirectoryName(destination), Guid.NewGuid().ToString("N") + ".tmp");
        try
        {
            File.Copy(template, temp);
            IntPtr h = BeginUpdateResource(temp, false);
            if (h == IntPtr.Zero) throw new Win32Exception();
            try
            {
                using (MemoryStream directory = new MemoryStream())
                using (BinaryWriter w = new BinaryWriter(directory))
                {
                    w.Write(ico, 0, 6);
                    for (int i = 0; i < Sizes.Length; ++i)
                    {
                        int pos = 6 + 16*i;
                        byte[] frame = new byte[BitConverter.ToInt32(ico, pos + 8)];
                        Buffer.BlockCopy(ico, BitConverter.ToInt32(ico, pos + 12), frame, 0, frame.Length);
                        Resource(h, 3, i+1, frame);
                        w.Write(ico, pos, 12); w.Write((ushort)(i+1));
                    }
                    Resource(h, 14, 1, directory.ToArray());
                }
            }
            catch { EndUpdateResource(h, true); throw; }
            if (!EndUpdateResource(h, false)) throw new Win32Exception();
            if (File.Exists(destination)) File.Replace(temp, destination, null);
            else File.Move(temp, destination);
            SHChangeNotify(0x2000, 5, destination, IntPtr.Zero);
        }
        finally { if (File.Exists(temp)) File.Delete(temp); }
    }
}