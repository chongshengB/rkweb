// RKWEB Magic Boot Sender - single-file WinForms tool.
// Sends UDP broadcast "RKWEB2:<cmd>[:<mac>]" to port 7777 so the board,
// during its boot network-listen window, boots the selected device or enters
// the web flasher. Compiled with the in-box .NET Framework csc (C# 5 compatible).
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Net;
using System.Net.NetworkInformation;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using System.Windows.Forms;

namespace RkwebMagicBoot
{
    internal class CmdDef
    {
        public string Label;
        public string Wire;
        public string AckId;
        public CmdDef(string label, string wire, string ackId)
        {
            Label = label;
            Wire = wire;
            AckId = ackId;
        }
    }

    internal class NicInfo
    {
        public IPAddress Ip;
        public IPAddress Mask;
        public string Name;
    }

    internal class Sender
    {
        public UdpClient Client;
        public IPEndPoint Limited;
        public IPEndPoint Directed;
        public IPAddress Ip;
    }

    internal class SendJob
    {
        public CmdDef Cmd;
        public string Payload;
        public byte[] Data;
        public List<Sender> Senders;
        public int Seconds;
    }

    internal static class Program
    {
        [STAThread]
        private static void Main()
        {
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            Application.Run(new MainForm());
        }
    }

    public class MainForm : Form
    {
        private readonly CmdDef[] _cmds = new CmdDef[]
        {
            new CmdDef("进入 Web 刷机", "web",  "web"),
            new CmdDef("TF 卡启动",      "tf",   "mmc1"),
            new CmdDef("eMMC 启动",       "emmc", "mmc0"),
            new CmdDef("USB 启动",        "usb",  "usb"),
            new CmdDef("NVMe 启动",      "nvme", "nvme"),
            new CmdDef("SATA 启动",      "sata", "scsi"),
        };

        private readonly List<NicInfo> _nics = new List<NicInfo>();
        private readonly List<Button> _cmdButtons = new List<Button>();

        private ComboBox _nicCombo;
        private TextBox _macBox;
        private NumericUpDown _secondsNum;
        private Button _stopBtn;
        private Label _statusLabel;
        private TextBox _logBox;

        private volatile bool _sending;
        private Thread _worker;

        public MainForm()
        {
            Text = "RKWEB 魔术包启动器 v1.1  (UDP 7777)";
            ClientSize = new Size(584, 668);
            StartPosition = FormStartPosition.CenterScreen;
            FormBorderStyle = FormBorderStyle.FixedSingle;
            MaximizeBox = false;
            Font = new Font("Microsoft YaHei UI", 9F);

            BuildUi();
            Load += delegate { EnumerateNics(); };
            FormClosing += delegate { StopSending(); };
        }

        private void BuildUi()
        {
            Label title = new Label();
            title.Text = "RKWEB 魔术包启动器";
            title.Font = new Font("Microsoft YaHei UI", 13F, FontStyle.Bold);
            title.Location = new Point(16, 12);
            title.AutoSize = true;
            Controls.Add(title);

            Label hint = new Label();
            hint.Text = "先点下面的启动项，再给板子上电 / 重启；板子开机监听期间收到包即执行。";
            hint.Location = new Point(16, 40);
            hint.Size = new Size(552, 18);
            Controls.Add(hint);

            GroupBox gbCmd = new GroupBox();
            gbCmd.Text = "启动项（广播 RKWEB2:<cmd> 到 UDP 7777）";
            gbCmd.Location = new Point(16, 64);
            gbCmd.Size = new Size(552, 176);
            Controls.Add(gbCmd);

            int[] xs = new int[] { 20, 292 };
            int[] ys = new int[] { 28, 74, 120 };
            for (int i = 0; i < _cmds.Length; i++)
            {
                Button b = new Button();
                b.Text = _cmds[i].Label;
                b.Location = new Point(xs[i % 2], ys[i / 2]);
                b.Size = new Size(240, 40);
                b.Font = new Font("Microsoft YaHei UI", 10F);
                CmdDef cmd = _cmds[i];
                b.Click += delegate { StartSend(cmd); };
                gbCmd.Controls.Add(b);
                _cmdButtons.Add(b);
            }

            GroupBox gbOpt = new GroupBox();
            gbOpt.Text = "选项";
            gbOpt.Location = new Point(16, 248);
            gbOpt.Size = new Size(552, 112);
            Controls.Add(gbOpt);

            Label lNic = new Label();
            lNic.Text = "网卡:";
            lNic.Location = new Point(20, 30);
            lNic.AutoSize = true;
            gbOpt.Controls.Add(lNic);

            _nicCombo = new ComboBox();
            _nicCombo.DropDownStyle = ComboBoxStyle.DropDownList;
            _nicCombo.Location = new Point(66, 27);
            _nicCombo.Size = new Size(236, 23);
            gbOpt.Controls.Add(_nicCombo);

            Label lMac = new Label();
            lMac.Text = "MAC(可选):";
            lMac.Location = new Point(318, 30);
            lMac.AutoSize = true;
            gbOpt.Controls.Add(lMac);

            _macBox = new TextBox();
            _macBox.Location = new Point(392, 27);
            _macBox.Size = new Size(140, 23);
            _macBox.Text = "";
            gbOpt.Controls.Add(_macBox);

            Label lSec = new Label();
            lSec.Text = "持续秒数:";
            lSec.Location = new Point(20, 68);
            lSec.AutoSize = true;
            gbOpt.Controls.Add(lSec);

            _secondsNum = new NumericUpDown();
            _secondsNum.Location = new Point(86, 65);
            _secondsNum.Size = new Size(70, 23);
            _secondsNum.Minimum = 5;
            _secondsNum.Maximum = 300;
            _secondsNum.Value = 60;
            gbOpt.Controls.Add(_secondsNum);

            Label lHint = new Label();
            lHint.Text = "MAC 留空 = 广播给所有板子；填 MAC 只唤醒指定板子。";
            lHint.Location = new Point(170, 68);
            lHint.Size = new Size(366, 18);
            gbOpt.Controls.Add(lHint);

            Label lFw = new Label();
            lFw.Text = "若 Windows 防火墙拦截入站 UDP，可能看不到 ACK，但不影响广播发送。";
            lFw.Location = new Point(20, 92);
            lFw.Size = new Size(512, 18);
            lFw.ForeColor = Color.DimGray;
            gbOpt.Controls.Add(lFw);

            _stopBtn = new Button();
            _stopBtn.Text = "停止发送";
            _stopBtn.Location = new Point(16, 372);
            _stopBtn.Size = new Size(110, 32);
            _stopBtn.Enabled = false;
            _stopBtn.Click += delegate { StopSending(); };
            Controls.Add(_stopBtn);

            _statusLabel = new Label();
            _statusLabel.Text = "就绪：选择一个启动项开始。";
            _statusLabel.Location = new Point(140, 380);
            _statusLabel.Size = new Size(428, 20);
            Controls.Add(_statusLabel);

            _logBox = new TextBox();
            _logBox.Multiline = true;
            _logBox.ReadOnly = true;
            _logBox.ScrollBars = ScrollBars.Vertical;
            _logBox.Location = new Point(16, 412);
            _logBox.Size = new Size(552, 244);
            _logBox.Font = new Font("Consolas", 9F);
            _logBox.BackColor = Color.FromArgb(30, 30, 30);
            _logBox.ForeColor = Color.FromArgb(220, 220, 220);
            Controls.Add(_logBox);
        }

        private void EnumerateNics()
        {
            _nics.Clear();
            _nicCombo.Items.Clear();
            _nicCombo.Items.Add("所有网卡（自动）");

            try
            {
                foreach (NetworkInterface ni in NetworkInterface.GetAllNetworkInterfaces())
                {
                    if (ni.OperationalStatus != OperationalStatus.Up) continue;
                    if (ni.NetworkInterfaceType == NetworkInterfaceType.Loopback) continue;
                    foreach (UnicastIPAddressInformation ua in ni.GetIPProperties().UnicastAddresses)
                    {
                        if (ua.Address.AddressFamily != AddressFamily.InterNetwork) continue;
                        string ip = ua.Address.ToString();
                        if (ip.StartsWith("169.254.")) continue;
                        _nics.Add(new NicInfo
                        {
                            Ip = ua.Address,
                            Mask = ua.IPv4Mask,
                            Name = ni.Name + "  (" + ip + ")"
                        });
                        _nicCombo.Items.Add(ni.Name + "  (" + ip + ")");
                    }
                }
            }
            catch (Exception ex)
            {
                Log("枚举网卡失败: " + ex.Message);
            }

            if (_nicCombo.Items.Count > 1)
                _nicCombo.SelectedIndex = 0;
            else
                _nicCombo.SelectedIndex = 0;

            Log("发现 " + _nics.Count + " 个可用 IPv4 网卡。");
        }

        private static string NormalizeMac(string s)
        {
            if (string.IsNullOrWhiteSpace(s)) return "";
            s = s.Trim().Replace('-', ':').Replace(" ", "");
            string[] parts = s.Split(':');
            if (parts.Length != 6) return null;
            foreach (string p in parts)
            {
                if (p.Length != 2) return null;
                int v;
                if (!int.TryParse(p, System.Globalization.NumberStyles.HexNumber,
                                  System.Globalization.CultureInfo.InvariantCulture, out v))
                    return null;
            }
            return s.ToLowerInvariant();
        }

        private static IPAddress DirectedBroadcast(IPAddress ip, IPAddress mask)
        {
            byte[] b = ip.GetAddressBytes();
            byte[] m = mask.GetAddressBytes();
            for (int i = 0; i < 4; i++)
                b[i] = (byte)(b[i] | ((~m[i]) & 0xFF));
            return new IPAddress(b);
        }

        private void StartSend(CmdDef cmd)
        {
            // A previous job may have ended without clearing the flag (e.g. the
            // deadline path); only block while its worker is actually alive.
            if (_sending)
            {
                if (_worker != null && _worker.IsAlive)
                    return;
                _sending = false;
            }

            string mac = NormalizeMac(_macBox.Text);
            if (mac == null)
            {
                MessageBox.Show("MAC 格式不正确，应为 6 段十六进制，例如 02:70:01:00:54:58；或留空广播。",
                                "MAC 格式错误", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }

            List<NicInfo> chosen = new List<NicInfo>();
            if (_nicCombo.SelectedIndex <= 0)
                chosen.AddRange(_nics);
            else
            {
                int idx = _nicCombo.SelectedIndex - 1;
                if (idx >= 0 && idx < _nics.Count)
                    chosen.Add(_nics[idx]);
            }
            if (chosen.Count == 0)
            {
                MessageBox.Show("没有可用的 IPv4 网卡，请检查网线 / 网卡，或在下拉框里指定。",
                                "无可用网卡", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }

            string payload = "RKWEB2:" + cmd.Wire;
            if (mac.Length > 0) payload += ":" + mac;
            byte[] data = Encoding.ASCII.GetBytes(payload);

            List<Sender> senders = new List<Sender>();
            try
            {
                foreach (NicInfo nic in chosen)
                {
                    UdpClient client = new UdpClient(new IPEndPoint(nic.Ip, 0));
                    client.EnableBroadcast = true;
                    client.Client.ReceiveTimeout = 100;
                    IPAddress directed = DirectedBroadcast(nic.Ip, nic.Mask);
                    senders.Add(new Sender
                    {
                        Client = client,
                        Ip = nic.Ip,
                        Limited = new IPEndPoint(IPAddress.Broadcast, 7777),
                        Directed = new IPEndPoint(directed, 7777)
                    });
                }
            }
            catch (Exception ex)
            {
                foreach (Sender s in senders) { try { s.Client.Close(); } catch { } }
                MessageBox.Show("创建 UDP socket 失败: " + ex.Message, "错误",
                                MessageBoxButtons.OK, MessageBoxIcon.Error);
                return;
            }

            SendJob job = new SendJob();
            job.Cmd = cmd;
            job.Payload = payload;
            job.Data = data;
            job.Senders = senders;
            job.Seconds = (int)_secondsNum.Value;

            _sending = true;
            foreach (Button b in _cmdButtons) b.Enabled = false;
            _stopBtn.Enabled = true;
            SetStatus("正在发送 [" + cmd.Label + "] ... 请给板子上电 / 重启");
            Log("==== 发送 " + payload + "  持续 " + job.Seconds + "s，网卡 " + chosen.Count + " 个 ====");

            _worker = new Thread(WorkerLoop);
            _worker.IsBackground = true;
            _worker.Start(job);
        }

        private void StopSending()
        {
            _sending = false;
        }

        private void WorkerLoop(object arg)
        {
            SendJob job = (SendJob)arg;
            bool acked = false;
            bool ackLogged = false;
            DateTime deadline = DateTime.Now.AddSeconds(job.Seconds);

            try
            {
                while (_sending && DateTime.Now < deadline)
                {
                    foreach (Sender s in job.Senders)
                    {
                        try { s.Client.Send(job.Data, job.Data.Length, s.Limited); }
                        catch { }
                        try { s.Client.Send(job.Data, job.Data.Length, s.Directed); }
                        catch { }
                    }

                    foreach (Sender s in job.Senders)
                    {
                        while (s.Client.Available > 0)
                        {
                            IPEndPoint ep = new IPEndPoint(IPAddress.Any, 0);
                            byte[] recv;
                            try { recv = s.Client.Receive(ref ep); }
                            catch { break; }

                            string msg = Encoding.ASCII.GetString(recv);
                            if (!msg.StartsWith("RKWEB-ACK:")) continue;

                            Log("ACK from " + ep.Address + " via " + s.Ip + " : " + msg);
                            string[] f = msg.Split(':');
                            string ackId = f.Length >= 3 ? f[2] : "";
                            bool match = (ackId == job.Cmd.AckId) ||
                                         (ackId.Length == 0 && job.Cmd.AckId == "web");
                            if (match)
                            {
                                acked = true;
                                _sending = false;
                                if (!ackLogged)
                                {
                                    ackLogged = true;
                                    Log("板子已确认 [" + job.Cmd.Label + "]，停止发送。");
                                }
                            }
                        }
                    }

                    for (int i = 0; i < 5 && _sending; i++)
                        Thread.Sleep(100);
                }
            }
            catch (Exception ex)
            {
                Log("发送线程异常: " + ex.Message);
            }
            finally
            {
                // Clear on every exit path (deadline reached, ACK, Stop,
                // exception); otherwise the next click is ignored by StartSend.
                _sending = false;

                foreach (Sender s in job.Senders)
                {
                    try { s.Client.Close(); } catch { }
                }

                try
                {
                    BeginInvoke((MethodInvoker)delegate
                    {
                        foreach (Button b in _cmdButtons) b.Enabled = true;
                        _stopBtn.Enabled = false;
                        if (acked)
                            SetStatus("板子已确认，正在执行：" + job.Cmd.Label);
                        else
                            SetStatus("发送结束（未收到 ACK 也可能已生效，请看板子屏幕）");
                        Log("---- 本轮结束 ----");
                    });
                }
                catch { }
            }
        }

        private void SetStatus(string text)
        {
            if (InvokeRequired)
            {
                try { BeginInvoke((MethodInvoker)delegate { SetStatus(text); }); } catch { }
                return;
            }
            _statusLabel.Text = text;
        }

        private void Log(string msg)
        {
            if (InvokeRequired)
            {
                try { BeginInvoke((MethodInvoker)delegate { Log(msg); }); } catch { }
                return;
            }
            _logBox.AppendText(DateTime.Now.ToString("HH:mm:ss") + "  " + msg + "\r\n");
        }
    }
}
