using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using System.Windows.Forms;

internal sealed partial class Wizard
{
    private void RefreshGames(string selected)
    {
        games.Clear();
        installed.Items.Clear();
        if (Directory.Exists(Import.Games))
            foreach (string folder in Directory.GetDirectories(Import.Games)
                     .Where(p => File.Exists(Path.Combine(p, "BVN.exe")) &&
                         (p.Equals(Import.Tester, StringComparison.OrdinalIgnoreCase) ||
                          File.Exists(Path.Combine(p, "document.json"))))
                     .OrderByDescending(p => File.GetLastWriteTimeUtc(Path.Combine(p, "BVN.exe"))))
            {
                games.Add(folder);
                installed.Items.Add(Path.GetFileName(folder));
            }
        if (games.Count == 0) installed.Items.Add("还没有转换好的游戏");
        installed.SelectedIndex = Math.Max(0, games.IndexOf(selected));
        installed.Enabled = start.Enabled = !busy && games.Count > 0;
    }

    private void Status(string text, Color color)
    {
        status.Text = text;
        status.ForeColor = color;
        tooltip.SetToolTip(status, text);
    }

    private void SelectInput(string[] args)
    {
        if (completed != null && iconName.Tag != null)
        {
            completed = null;
            SetIcon(null);
            iconPending = false;
        }
        current = null;
        completed = null;
        bar.Visible = false;
        duration.Text = "";
        workers = detail.Text = "";
        reused = movies = 0;
        title.Text = "导入游戏或素材";
        path.Text = "拖入解压后的游戏文件夹，或点右侧按钮选择。";
        hint.Text = "自动查找游戏入口、人物和外带 SWF，同一目录再次转换会跳过未变内容。";
        primary.Text = "开始转换";
        Status("完整游戏保存在「游戏」，纯素材文件夹保存在「转换结果」。", Muted);
        if (args.Length > 0)
        {
            try
            {
                current = Import.Identify(args);
                title.Text = current.Title;
                path.Text = args.Length == 1 ? current.Paths[0] : args.Length + " 个文件夹";
                hint.Text = current.Hint;
                primary.Text = current.Action;
                Status(current.CreatesGame ? "原文件会保留。首次导入时会读取原游戏设置。" : "已选好输入，可以开始。", Muted);
            }
            catch (Exception ex) { Status(ex.Message, Red); }
        }
        tooltip.SetToolTip(path, current == null ? "" : String.Join("\n", current.Paths));
        tooltip.SetToolTip(hint, hint.Text);
        UpdateButtons();
        if (current != null) primary.Focus();
    }

    private void UpdateSpeedNote()
    {
        highPerformance.Enabled = !busy;
        performanceNote.Text = highPerformance.Checked ? "已开启并行加速。CPU 和内存占用较高，其他程序可能卡顿。"
            : "可加快首次转换。CPU 和内存占用较高，其他程序可能卡顿。";
    }

    private void UpdateButtons()
    {
        UpdateSpeedNote();
        folder.Enabled = !busy;
        bool image = current == null || (current.CreatesGame && (completed == null || !completed.library));
        choose.Enabled = !busy && image;
        reset.Enabled = choose.Enabled && iconName.Tag != null;
        iconName.Text = image ? (string)iconName.Tag ?? "默认图标，可选 PNG / JPG / ICO"
                             : "仅在转换完整游戏时使用";
        bool canStart = completed != null && !completed.library && !iconPending && !busy;
        Highlight(primary, !canStart);
        Highlight(start, canStart);
        AcceptButton = canStart ? start : primary;
        primary.Enabled = !busy;
        bool showLog = !busy && File.Exists(Import.Log);
        log.Visible = showLog;
        showResult.Visible = !busy && (completed != null || games.Count > 0);
        showResult.Left = Px(showLog ? 128 : 22);
        installed.Enabled = start.Enabled = !busy && games.Count > 0;
    }

    private void Progress(string line)
    {
        if (line.StartsWith("[workers] "))
        {
            workers = line.Substring(10);
            detail.Text = workers;
            return;
        }
        Match stats = Regex.Match(line, @"^找到 (\d+) 个 SWF，复用 (\d+) 个，需编译 (\d+) 个");
        if (stats.Success && int.TryParse(stats.Groups[1].Value, out movies) &&
            int.TryParse(stats.Groups[2].Value, out reused))
        {
            detail.Text = String.Format("共 {0} 个 SWF    已复用 {1} 个    {2}", movies, reused, workers);
            progressFill.Width = (int)((long)reused * bar.Width / Math.Max(1, movies));
        }
        Match m = progress.Match(line);
        int done, total;
        if (m.Success && int.TryParse(m.Groups[1].Value, out done) &&
            int.TryParse(m.Groups[2].Value, out total) && total > 0)
        {
            progressFill.Width = (int)Math.Min(bar.Width, ((long)reused + done) * bar.Width / (total + reused));
            string movie = line.Substring(m.Length).Trim();
            if (!movie.EndsWith(".swf",StringComparison.OrdinalIgnoreCase) && !movie.EndsWith("内嵌 SWF")) movie = "";
            Status(done == total ? "正在校验转换结果…" : String.Format("正在编译    {0} / {1}    {2}", done, total, movie), Ink);
        }
        else if (line.StartsWith("正在") || line.StartsWith("找到 ") || line.Contains("正在转换 AS3"))
            Status(line, Ink);
        else if (line.StartsWith("[atlas]")) Status("正在准备贴图缓存…", Ink);
    }

    private async void Convert(Import operation)
    {
        if (busy || operation == null) return;
        completed = null;
        busy = true;
        bool fast = highPerformance.Checked && highPerformance.Enabled;
        workers = detail.Text = "";
        reused = movies = 0;
        bar.Visible = true;
        progressFill.Width = 0;
        primary.Text = "转换中…";
        UpdateButtons();
        Status("读取文件…", Ink);
        elapsed.Restart();
        timer.Start();
        try
        {
            var result = await Task.Run(delegate {
                return operation.Run(delegate(string line) {
                    if (line.StartsWith("[") || line.StartsWith("正在") || line.StartsWith("找到 ") || line.Contains("正在转换 AS3"))
                        BeginInvoke((Action)delegate { if (busy) Progress(line); });
                }, fast);
            });
            if (operation.CreatesGame && !result.library)
            {
                Status("写入游戏图标…", Ink);
                InstallIcon(result.Directory);
            }
            current = operation;
            completed = result;
            RefreshGames(result.Directory);
            progressFill.Width = bar.Width;
            Status(result.message, Ink);
            detail.Text = result.library ? "已保留子目录结构，点「打开目录」查看结果。" : current.Mode == "folder" && !result.tester
                ? "3.3 长按连招选「经典模式」，对战 60 帧选中画质或更高。" : "";
        }
        catch (Exception ex)
        {
            bar.Visible = false;
            Status(ex.Message, Red);
        }
        finally
        {
            timer.Stop();
            elapsed.Stop();
            busy = false;
            primary.Text = completed == null ? current.Action : completed.tester ? "启动游戏" : "再次转换";
            UpdateButtons();
            if (completed != null && !completed.library && start.Enabled) start.Focus();
        }
    }

    private bool iconPending;

    private void InstallIcon(string location)
    {
        try
        {
            string data = Path.Combine(location, "data");
            string user = Path.Combine(data, "user");
            string cache = Path.Combine(user, "game-icon.png");
            foreach (string path in new [] {data, user, cache})
                if ((Directory.Exists(path) || File.Exists(path)) &&
                    (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                    throw new IOException("图标目录中包含链接。");
            bool restore = !iconPending && File.Exists(cache);
            if (restore)
            {
                using (var saved = Icons.Open(cache))
                {
                    var old = preview.Image;
                    preview.Image = new Bitmap(saved);
                    if (old != null) old.Dispose();
                }
                iconName.Tag = iconName.Text = "沿用此游戏的自定义图标";
                tooltip.SetToolTip(iconName, iconName.Text);
            }
            string player = Path.Combine(location, "BVN.exe");
            if (iconName.Tag != null)
            {
                Icons.Install(Import.Player, player, preview.Image);
                if (!restore)
                {
                    Directory.CreateDirectory(user);
                    string temp = Path.Combine(user, Guid.NewGuid().ToString("N") + ".tmp");
                    try
                    {
                        preview.Image.Save(temp, System.Drawing.Imaging.ImageFormat.Png);
                        if (File.Exists(cache)) File.Replace(temp, cache, null);
                        else File.Move(temp, cache);
                    }
                    finally { if (File.Exists(temp)) File.Delete(temp); }
                }
            }
            else
            {
                Icons.CopyTemplate(Import.Player, player);
                if (iconPending && File.Exists(cache)) File.Delete(cache);
            }
        }
        catch (IOException ex) { throw new IOException("无法更新游戏图标，请关闭运行中的游戏后重试。", ex); }
        iconPending = false;
    }

    private void MainAction(object sender, EventArgs args)
    {
        if (busy) return;
        if (current == null) { SelectFolder(sender, args); return; }
        if (completed != null && current.CreatesGame && iconPending)
        {
            try
            {
                InstallIcon(completed.Directory);
                primary.Text = completed.tester ? "启动游戏" : "再次转换";
                Status("已更新游戏图标。", Ink);
                UpdateButtons();
            }
            catch (Exception ex) { Status(ex.Message, Red); }
        }
        else if (completed == null || !completed.tester) Convert(current);
        else Play(completed.Directory, completed.profile);
    }

    private void Play(string directory, string profile)
    {
        try { Import.Play(directory, profile); }
        catch (Exception ex) { Status("启动失败。" + ex.Message, Red); }
    }

    private void OpenOutput()
    {
        string dir = completed == null ? Import.Games : completed.Directory;
        try { using (Process p = Process.Start(new ProcessStartInfo(dir) { UseShellExecute = true })) { } }
        catch (Exception ex) { Status(ex.Message, Red); }
    }

    private void OpenLog()
    {
        try
        {
            string editor = Path.Combine(Environment.SystemDirectory, "notepad.exe");
            using (Process p = Process.Start(editor, Import.QuotePath(Import.Log))) { }
        }
        catch (Exception ex) { Status(ex.Message, Red); }
    }
}