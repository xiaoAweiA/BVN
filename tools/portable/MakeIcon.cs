// Build-time utility. The converter uses the same encoder as its default icon.
using System.Drawing;
using System.IO;

internal static class MakeIcon
{
    public static void Main(string[] args)
    {
        using (Bitmap image = args.Length > 3 ? Icons.Open(args[3]) : Icons.Mark())
        {
            File.WriteAllBytes(args[0], Icons.Encode(image));
            Icons.Install(Path.GetFullPath(args[1]), Path.GetFullPath(args[2]), image);
        }
    }
}