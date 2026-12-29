using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Windows.Forms;

internal sealed partial class Wizard : Form
{
    [DllImport("user32.dll")] private static extern bool SetProcessDPIAware();

    [STAThread]
    internal static void Main(string[] args)
    {
        SetProcessDPIAware();
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        float dpi;
        using (Graphics screen = Graphics.FromHwnd(IntPtr.Zero)) dpi = screen.DpiX / 96f;
        Application.Run(new Wizard(args, dpi));
    }

    private static readonly Color Ink = Color.FromArgb(33, 33, 33);
    private static readonly Color Muted = Color.FromArgb(90, 90, 90);
    private static readonly Color Soft = Color.FromArgb(246, 246, 246);
    private static readonly Color Red = Color.FromArgb(198, 26, 33);
    private static readonly Color Edge = Color.FromArgb(219, 219, 219);
    private readonly float scale;
    private readonly Label title, path, hint, status, duration, iconName;
    private readonly Button folder, choose, reset, primary, showResult, start, log;
    private readonly Panel bar, progressFill;
    private readonly PictureBox preview;
    private readonly CheckBox highPerformance;
    private readonly Label performanceNote, detail;
    private string workers = "";
    private int reused, movies;
    private readonly ComboBox installed;
    private Import current;
    private Import.Result completed;
    private bool busy;
    private readonly Stopwatch elapsed = new Stopwatch();
    private readonly Timer timer = new Timer { Interval = 250 };
    private readonly List<string> games = new List<string>();
    private readonly ToolTip tooltip = new ToolTip();
    private readonly Regex progress = new Regex(@"^\[(\d+)/(\d+)\]");

    private int Px(int value) { return (int)Math.Round(scale * value); }
    private Rectangle Rect(int x, int y, int w, int h) { return new Rectangle(Px(x), Px(y), Px(w), Px(h)); }
    private Font UiFont(int size, bool bold)
    {
        return new Font("Microsoft YaHei UI", size * scale, bold ? FontStyle.Bold : FontStyle.Regular, GraphicsUnit.Pixel);
    }

    private Label TextAt(string text, Rectangle rect, int size, Color color, bool bold)
    {
        var label = new Label {
            Text = text, Bounds = rect, AutoEllipsis = true, ForeColor = color, UseMnemonic = false,
            TextAlign = ContentAlignment.MiddleLeft, BackColor = Color.Transparent, Font = UiFont(size, bold)
        };
        Controls.Add(label);
        return label;
    }

    private Button ButtonAt(string text, Rectangle rect, EventHandler action, bool accent = false)
    {
        var b = new Button {
            Text = text, Bounds = rect, BackColor = accent ? Red : Color.White,
            ForeColor = accent ? Color.White : Ink, FlatStyle = FlatStyle.Flat,
            UseVisualStyleBackColor = false, Cursor = Cursors.Hand, Font = UiFont(14, accent)
        };
        b.FlatAppearance.BorderSize = accent ? 0 : 1;
        b.FlatAppearance.BorderColor = Edge;
        Highlight(b, accent);
        b.EnabledChanged += delegate { Highlight(b, b.FlatAppearance.BorderSize == 0); };
        b.Click += action;
        Controls.Add(b);
        return b;
    }

    private void Highlight(Button b, bool accent)
    {
        b.FlatAppearance.BorderSize = accent ? 0 : 1;
        b.BackColor = !b.Enabled ? Soft : accent ? Red : Color.White;
        b.ForeColor = accent ? Color.White : Ink;
        b.FlatAppearance.MouseOverBackColor = accent ? Color.FromArgb(175, 12, 20) : Soft;
        b.FlatAppearance.MouseDownBackColor = accent ? Color.FromArgb(143, 14, 20) : Edge;
    }

    protected override void OnPaintBackground(PaintEventArgs e)
    {
        base.OnPaintBackground(e);
        using (Brush fill = new SolidBrush(Soft))
            e.Graphics.FillRectangle(fill, Rect(0, 345, 598, 90));
        using (Pen line = new Pen(Edge))
        {
            e.Graphics.DrawLine(line, Px(22), Px(105), Px(576), Px(105));
            e.Graphics.DrawLine(line, Px(22), Px(181), Px(576), Px(181));
            e.Graphics.DrawLine(line, 0, Px(345), Px(598), Px(345));
        }
    }

    internal Wizard(string[] args, float dpi)
    {
        scale = dpi;
        SuspendLayout();
        Text = "BVN  ·  导入与转换";
        Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath);
        StartPosition = FormStartPosition.CenterScreen;
        AutoScaleMode = AutoScaleMode.None;
        FormBorderStyle = FormBorderStyle.FixedSingle;
        MaximizeBox = false;
        ClientSize = new Size(Px(598), Px(435));
        BackColor = Color.White;
        Font = UiFont(14, false);
        AllowDrop = true;
        title = TextAt("", Rect(22,14,385,34), 19, Ink, true);
        path = TextAt("", Rect(22,48,554,24), 14, Ink, false);
        hint = TextAt("", Rect(22,72,554,25), 13, Muted, false);
        folder = ButtonAt("选择文件夹", Rect(440,15,136,34), SelectFolder);

        preview = new PictureBox { Bounds=Rect(22,122,42,42), SizeMode = PictureBoxSizeMode.Zoom, BackColor=Color.White };
        Controls.Add(preview);
        TextAt("游戏图标", Rect(78,118,252,25), 15, Ink, true);
        iconName = TextAt("", Rect(78,143,256,25), 13, Muted, false);
        choose = ButtonAt("选择图标", Rect(347,126,113,34), SelectIcon);
        reset = ButtonAt("恢复默认", Rect(470,126,106,34), delegate { SetIcon(null); });
        SetIcon(null);
        iconPending = false;

        highPerformance = new CheckBox {
            Text = "高性能编译", Bounds = Rect(22,192,123,33), Font = UiFont(14,true),
            ForeColor = Ink, Cursor = Cursors.Hand, UseVisualStyleBackColor = true,
            AccessibleDescription = "允许增加并行任务，可能导致其他程序卡顿。"
        };
        Controls.Add(highPerformance);
        performanceNote = TextAt("", Rect(150,192,426,33), 13, Muted, false);
        highPerformance.CheckedChanged += delegate { UpdateSpeedNote(); };
        detail = TextAt("", Rect(22,269,554,21), 12, Muted, false);
        bar = new Panel { Bounds = Rect(22,238,554,4), BackColor=Edge, Visible=false };
        progressFill = new Panel { Bounds = Rect(0,0,0,4), BackColor=Red };
        bar.Controls.Add(progressFill);
        Controls.Add(bar);
        status = TextAt("", Rect(22,249,484,23), 13, Muted, false);
        duration = TextAt("", Rect(510,249,66,23), 13, Muted, false);
        duration.TextAlign = ContentAlignment.MiddleRight;
        log = ButtonAt("查看日志", Rect(22,295,96,34), delegate { OpenLog(); });
        showResult = ButtonAt("打开目录", Rect(128,295,96,34), delegate { OpenOutput(); });
        primary = ButtonAt("开始转换",Rect(440,293,136,38),MainAction,true);
        AcceptButton = primary;

        TextAt("已导入的游戏", Rect(22,354,424,25), 14, Ink, true);
        installed = new ComboBox {
            Location = new Point(Px(22),Px(384)), Width = Px(406),
            DropDownStyle=ComboBoxStyle.DropDownList, DrawMode=DrawMode.OwnerDrawFixed,
            ItemHeight = Px(32) - 6, Font = UiFont(14,false), BackColor = Color.White, ForeColor = Ink,
            FlatStyle = FlatStyle.Standard
        };
        installed.DrawItem += delegate(object sender, DrawItemEventArgs e) {
            if (e.Index < 0) return;
            e.DrawBackground();
            Rectangle rect = e.Bounds;
            rect.Inflate(-Px(6), 0);
            TextRenderer.DrawText(e.Graphics, installed.Items[e.Index].ToString(), e.Font, rect, e.ForeColor,
                                  TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis |
                                  TextFormatFlags.NoPrefix);
        };
        Controls.Add(installed);
        start = ButtonAt("启动游戏", Rect(440,383,136,35),
                         delegate { if (installed.SelectedIndex >= 0) Play(games[installed.SelectedIndex],""); });
        DragEnter += delegate(object s, DragEventArgs e) {
            if (!busy && e.Data.GetDataPresent(DataFormats.FileDrop)) e.Effect = DragDropEffects.Copy;
        };
        DragDrop += delegate(object s, DragEventArgs e) {
            if (busy || !e.Data.GetDataPresent(DataFormats.FileDrop)) return;
            string[] paths = (string[])e.Data.GetData(DataFormats.FileDrop);
            if (choose.Enabled && paths.Length == 1 && Regex.IsMatch(paths[0], @"\.(png|jpe?g|ico)$", RegexOptions.IgnoreCase))
                SetIcon(paths[0]);
            else SelectInput(paths);
        };
        FormClosing += delegate(object s, FormClosingEventArgs e) {
            if (busy && e.CloseReason == CloseReason.UserClosing) {
                e.Cancel = true; WindowState = FormWindowState.Minimized;
            }
        };
        timer.Tick += delegate {
            duration.Text = String.Format("{0:00}:{1:00}", (int)elapsed.Elapsed.TotalMinutes, elapsed.Elapsed.Seconds);
        };
        Shown += delegate {
            RefreshGames(null);
            SelectInput(args);
        };
        ResumeLayout();
    }

    private void SetIcon(string image)
    {
        try
        {
            Bitmap value = image == null ? Icons.Mark() : Icons.Open(image);
            Image old = preview.Image;
            preview.Image = value;
            if (old != null) old.Dispose();
            iconName.Text = image == null ? "默认 BVN 图标    ·    可选 PNG / JPG / ICO" : Path.GetFileName(image);
            iconName.Tag = image == null ? null : Path.GetFileName(image);
            reset.Enabled = image != null;
            tooltip.SetToolTip(iconName, iconName.Text);
            iconPending = true;
            if (completed != null && !completed.library && current.CreatesGame)
            {
                primary.Text = "应用图标";
                UpdateButtons();
                Status("点「应用图标」更新刚转换的游戏。", Muted);
            }
        }
        catch (Exception) { Status("无法读取图标。请选一张 16 MB 以内的 PNG、JPG 或 ICO。", Red); }
    }

    private void SelectIcon(object sender, EventArgs e)
    {
        using (var picker = new OpenFileDialog {
            Title = "选择游戏图标", Filter = "图片和图标|*.png;*.jpg;*.jpeg;*.ico", CheckFileExists = true
        }) if (picker.ShowDialog(this) == DialogResult.OK) SetIcon(picker.FileName);
    }

    private void SelectFolder(object sender, EventArgs e)
    {
        using (var picker = new FolderBrowserDialog {
            Description = "选择解压后的游戏文件夹，也可以选上一级目录。",
            ShowNewFolderButton = false
        }) if (picker.ShowDialog(this) == DialogResult.OK) SelectInput(new[] { picker.SelectedPath });
    }

}
