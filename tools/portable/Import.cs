using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;

internal sealed class Import
{
    internal static readonly string Root = AppDomain.CurrentDomain.BaseDirectory;
    internal static readonly string Runtime = Path.Combine(Root, "runtime");
    internal static readonly string Games = Path.Combine(Root, "游戏");
    internal static readonly string Tester = Path.Combine(Games, "FighterTester");
    internal static readonly string Log = Path.Combine(Runtime, "import.log");
    internal static readonly string Player = Path.Combine(Runtime, "BVN.exe");
    private static readonly string Python = Path.Combine(Runtime, @".venv\Scripts\python.exe");
    internal string[] Paths;
    internal string Mode, Title, Hint, Action;
    internal bool CreatesGame { get { return Mode == "folder" || Mode == "tester"; } }
    internal static bool CanTry { get { return File.Exists(Path.Combine(Tester, "BVN.exe")); } }

    internal sealed class Result
    {
        public string target { get; set; }
        public string profile { get; set; }
        public string message { get; set; }
        public bool library { get; set; }
        public bool tester { get; set; }
        public string Directory { get; set; }
    }

    private Import(string[] paths, string mode, string title, string hint, string action)
    {
        Paths = paths; Mode = mode; Title = title; Hint = hint; Action = action;
    }

    internal static Import Identify(string[] input)
    {
        string[] paths = input.Select(Path.GetFullPath).ToArray();
        if (paths.Length == 0 || !paths.All(Directory.Exists))
            throw new ArgumentException("请选择文件夹，子目录中的 SWF 会一起编译。");
        if (paths.Length == 1)
        {
            string folder = paths[0];
            if (Path.GetFileName(folder).Equals("assets", StringComparison.OrdinalIgnoreCase))
            {
                DirectoryInfo parent = Directory.GetParent(folder);
                if (parent != null && (File.Exists(Path.Combine(parent.FullName, "launch.swf")) ||
                                       File.Exists(Path.Combine(parent.FullName, "FighterTester.swf"))))
                    folder = paths[0] = parent.FullName;
            }
            if (File.Exists(Path.Combine(folder, "launch.swf")) && Directory.Exists(Path.Combine(folder, "assets")))
                return new Import(paths, "folder", "桌面版游戏",
                    "自动导入人物和外带 SWF。再次转换时只编译有变化的内容。", "转换游戏");
            if (File.Exists(Path.Combine(folder, "FighterTester.swf")) && Directory.Exists(Path.Combine(folder, "assets")))
                return new Import(paths, "tester", "人物试打版",
                    "导入基础游戏后，可以继续导入人物包文件夹。", "导入基础包");
            bool pack = File.Exists(Path.Combine(folder, "assets", "config", "fighter.xml"))
                     || File.Exists(Path.Combine(folder, "config", "fighter.xml"));
            if (!pack || !CanTry || File.Exists(Path.Combine(folder, "document.json")))
                return new Import(paths, "folder", "已选择文件夹",
                    "自动识别游戏入口。纯素材文件夹中的 SWF 会编译到「转换结果」。", "开始转换");
        }
        if (!CanTry) throw new ArgumentException("请一次选择一个游戏或素材文件夹。");
        return new Import(paths, "mods", paths.Length > 1 ? "合并人物包" : "导入人物包",
            "更新试打版人物库。请保留素材所在的文件夹。", "导入人物包");
    }

    // Pass paths as arguments to python.exe, never to a command shell.
    internal static string QuotePath(string path)
    {
        if (path.Contains("\"")) throw new ArgumentException("路径包含无效字符。");
        return "\"" + path + new string('\\', path.Length - path.TrimEnd('\\').Length) + "\"";
    }

    internal Result Run(Action<string> progress, bool highPerformance)
    {
        if (!File.Exists(Python) || !File.Exists(Player))
            throw new FileNotFoundException("缺少运行文件。请完整解压 ZIP，保留旁边的 runtime 文件夹。");
        string output = Path.Combine(Runtime, "import-result.json");
        FileStream gate;
        try { gate = File.Open(Path.Combine(Runtime, "import.lock"), FileMode.OpenOrCreate, FileAccess.Write, FileShare.None); }
        catch (IOException) { throw new IOException("另一个导入任务仍在进行。请等它结束后再试。"); }
        using (gate)
        {
            if (File.Exists(output)) File.Delete(output);
            string last = "";
            using (StreamWriter log = new StreamWriter(Log, false, Encoding.UTF8))
            using (Process process = new Process())
            {
                process.StartInfo = new ProcessStartInfo(Python,
                    "-B -X utf8 -u -m compiler.portable " +
                    (highPerformance ? "--high-performance " : "") + Mode + " -- " +
                    string.Join(" ", Paths.Select(QuotePath)))
                {
                    WorkingDirectory = Runtime, UseShellExecute = false, CreateNoWindow = true,
                    WindowStyle = ProcessWindowStyle.Hidden,
                    RedirectStandardOutput = true, RedirectStandardError = true,
                    StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8
                };
                DataReceivedEventHandler receive = delegate(object sender, DataReceivedEventArgs e)
                {
                    if (string.IsNullOrWhiteSpace(e.Data)) return;
                    lock (log)
                    {
                        log.WriteLine(e.Data);
                        log.Flush();
                        if (e.Data.Length <= 160 && Regex.IsMatch(e.Data, @"^[\u3400-\u9fff]")) last = e.Data;
                    }
                    progress(e.Data);
                };
                process.OutputDataReceived += receive;
                process.ErrorDataReceived += receive;
                process.Start();
                process.BeginOutputReadLine();
                process.BeginErrorReadLine();
                process.WaitForExit();
                if (process.ExitCode != 0 || !File.Exists(output))
                    throw new InvalidOperationException(last.Length == 0 || last.Contains("正在") ? "转换失败。请检查资源文件，或打开日志查看细节。" : last);
            }
            Result result = new JavaScriptSerializer().Deserialize<Result>(File.ReadAllText(output));
            if (result == null || string.IsNullOrEmpty(result.target) || result.target != Path.GetFileName(result.target)
                || result.target == ".." || result.target == "." ||
                !Regex.IsMatch(result.profile ?? "", @"\A(?:[a-f0-9]{24})?\z"))
                throw new InvalidDataException("无法读取导入结果，请重新转换。");
            string parent = result.library ? Path.Combine(Root, "转换结果") : Games;
            result.Directory = Path.Combine(parent, result.target);
            if (!Directory.Exists(result.Directory) ||
                (File.GetAttributes(result.Directory) & FileAttributes.ReparsePoint) != 0)
                throw new InvalidDataException("请检查输出目录是否完整。");
            return result;
        }
    }

    internal static void Play(string folder, string profile)
    {
        var app = new ProcessStartInfo(Path.Combine(folder, "BVN.exe"))
        {
            WorkingDirectory = folder, UseShellExecute = false
        };
        app.EnvironmentVariables.Remove("BVN_MOD_PROFILE");
        if (!string.IsNullOrEmpty(profile)) app.EnvironmentVariables["BVN_MOD_PROFILE"] = profile;
        using (Process p = Process.Start(app)) { }
    }
}