using ScottPlot;
using System.IO.Ports;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Windows;
using System.Windows.Threading;

namespace SuszarniaSlodu;

public partial class MainWindow : Window
{
    private SerialPort? _serialPort;
    private string _connectedPort = "";
    private DateTime _lastPacketTime = DateTime.MinValue;
    private readonly DispatcherTimer _watchdog = new() { Interval = TimeSpan.FromSeconds(1) };

    private readonly List<double> _timeSec = new();
    private readonly List<double> _tUnderList = new();
    private readonly List<double> _tOverList = new();
    private readonly List<double> _tHeaterList = new();
    private readonly List<double> _tRecircList = new();
    private readonly List<double> _tTargetList = new();

    public MainWindow()
    {
        InitializeComponent();
        RefreshPorts();
        SetupPlot();

        _watchdog.Tick += (_, _) =>
        {
            if (!string.IsNullOrEmpty(_connectedPort) && (DateTime.Now - _lastPacketTime).TotalSeconds > 3.0)
                Disconnect("Utracono połączenie (odpięto kabel)");
        };
        _watchdog.Start();
    }

    private void SetupPlot()
    {
        TempPlot.Plot.FigureBackground.Color = Color.FromHex("#2B2D38");
        TempPlot.Plot.DataBackground.Color = Color.FromHex("#1E1E24");
        TempPlot.Plot.Axes.Color(Color.FromHex("#B0BEC5"));
        TempPlot.Plot.Grid.MajorLineColor = Color.FromHex("#37474F");
        TempPlot.Plot.XLabel("Czas (s)");
        TempPlot.Plot.YLabel("Temperatura (°C)");
        TempPlot.Plot.ShowLegend(Alignment.UpperLeft);
        TempPlot.Refresh();
    }

    private void RefreshPorts()
    {
        CmbPorts.ItemsSource = SerialPort.GetPortNames();
        if (CmbPorts.Items.Count > 0 && CmbPorts.SelectedIndex < 0)
            CmbPorts.SelectedIndex = 0;
    }

    private void BtnRefresh_Click(object sender, RoutedEventArgs e) => RefreshPorts();

    private void BtnConnect_Click(object sender, RoutedEventArgs e)
    {
        if (!string.IsNullOrEmpty(_connectedPort))
        {
            Disconnect("Rozłączono");
            return;
        }

        if (CmbPorts.SelectedItem == null) return;
        string port = CmbPorts.SelectedItem.ToString()!;

        try
        {
            _serialPort = new SerialPort(port, 115200)
            {
                NewLine = "\n",
                DtrEnable = false,
                RtsEnable = false,
                ReadTimeout = 500
            };
            _serialPort.DataReceived += SerialPort_DataReceived;
            _serialPort.Open();

            _connectedPort = port;
            _lastPacketTime = DateTime.Now;
            BtnConnect.Content = "Rozłącz";
            TxtStatus.Text = $"Połączono ({port})";
            TxtStatus.Foreground = System.Windows.Media.Brushes.LightGreen;
        }
        catch (Exception ex)
        {
            Disconnect("Błąd połączenia");
            MessageBox.Show($"Błąd: {ex.Message}");
        }
    }

    private void Disconnect(string status)
    {
        _connectedPort = "";
        BtnConnect.Content = "Połącz";
        TxtStatus.Text = status;
        TxtStatus.Foreground = System.Windows.Media.Brushes.Salmon;

        var oldPort = _serialPort;
        _serialPort = null;
        if (oldPort != null)
        {
            oldPort.DataReceived -= SerialPort_DataReceived;
            Task.Run(() => { try { oldPort.Close(); oldPort.Dispose(); } catch { } });
        }
        RefreshPorts();
    }

    private void SerialPort_DataReceived(object sender, SerialDataReceivedEventArgs e)
    {
        try
        {
            while (_serialPort != null && _serialPort.IsOpen && _serialPort.BytesToRead > 0)
            {
                string line = _serialPort.ReadLine().Trim();
                if (!line.StartsWith("{")) continue;

                var data = JsonSerializer.Deserialize<TelemetryData>(line);
                if (data != null)
                    Dispatcher.BeginInvoke(() => UpdateUI(data));
            }
        }
        catch { }
    }

    private void UpdateUI(TelemetryData d)
    {
        _lastPacketTime = DateTime.Now;
        TxtSimMode.Text = d.Sim ? "[SYMULACJA]" : "[DS18B20]";
        TxtStageName.Text = d.StageName;

        int rem = Math.Max(0, d.StageTotal - d.StageElapsed);
        TxtTimeInfo.Text = $"Etap: {FormatSec(d.StageElapsed)} | Zostało: {FormatSec(rem)} | Razem: {FormatSec(d.TotalElapsed)}";
        TxtHeaterInfo.Text = $"Moc: {d.PowerPct}% | SSR: {(d.HeaterOn ? "ON" : "OFF")}";

        TxtTUnder.Text = $"{d.TUnder:F1} °C";
        TxtTTarget.Text = $"Cel: {d.TTarget:F1} °C";
        TxtTOver.Text = $"{d.TOver:F1} °C";
        TxtTHeater.Text = $"{d.THeater:F1} °C";
        TxtTRecirc.Text = $"{d.TRecirc:F1} °C";

        _timeSec.Add(d.TotalElapsed);
        _tUnderList.Add(d.TUnder);
        _tOverList.Add(d.TOver);
        _tHeaterList.Add(d.THeater);
        _tRecircList.Add(d.TRecirc);
        _tTargetList.Add(d.TTarget);

        TempPlot.Plot.Clear();
        AddSeries(_tUnderList, "1. Pod słodem", "#FF5252", 2);
        AddSeries(_tOverList, "2. Nad słodem", "#448AFF", 2);
        AddSeries(_tHeaterList, "3. Za grzałkami", "#FFAB40", 1.5f);
        AddSeries(_tRecircList, "4. Recyrkulacja", "#69F0AE", 1.5f);

        var target = TempPlot.Plot.Add.Scatter(_timeSec.ToArray(), _tTargetList.ToArray());
        target.LegendText = "Cel";
        target.Color = Color.FromHex("#E0E0E0");
        target.LinePattern = LinePattern.Dashed;

        TempPlot.Plot.Axes.AutoScale();
        TempPlot.Refresh();
    }

    private void AddSeries(List<double> values, string label, string hexColor, float width)
    {
        var s = TempPlot.Plot.Add.Scatter(_timeSec.ToArray(), values.ToArray());
        s.LegendText = label;
        s.Color = Color.FromHex(hexColor);
        s.LineWidth = width;
    }

    private void SendCommand(object payload)
    {
        if (_serialPort == null || !_serialPort.IsOpen) return;
        try { _serialPort.WriteLine(JsonSerializer.Serialize(payload)); }
        catch { Disconnect("Utracono połączenie"); }
    }

    private void BtnSetStage_Click(object sender, RoutedEventArgs e) => SendCommand(new { cmd = "SET_STAGE", stage = CmbStageSelect.SelectedIndex });
    private void BtnSetTemp_Click(object sender, RoutedEventArgs e) { if (double.TryParse(TxtNewTemp.Text.Replace(',', '.'), System.Globalization.NumberStyles.Any, System.Globalization.CultureInfo.InvariantCulture, out double t)) SendCommand(new { cmd = "SET_TEMP", temp = t }); }
    private void BtnSetMinutes_Click(object sender, RoutedEventArgs e) { if (int.TryParse(TxtNewMinutes.Text, out int m)) SendCommand(new { cmd = "SET_REMAINING_MIN", minutes = m }); }
    private void BtnPause_Click(object sender, RoutedEventArgs e) => SendCommand(new { cmd = "SET_RUN", run = false });
    private void BtnResume_Click(object sender, RoutedEventArgs e) => SendCommand(new { cmd = "SET_RUN", run = true });

    private static string FormatSec(int s) => TimeSpan.FromSeconds(s).ToString(@"hh\:mm\:ss");
}

public class TelemetryData
{
    [JsonPropertyName("sim")] public bool Sim { get; set; }
    [JsonPropertyName("run")] public bool Run { get; set; }
    [JsonPropertyName("stage")] public int Stage { get; set; }
    [JsonPropertyName("stageName")] public string StageName { get; set; } = "";
    [JsonPropertyName("stageElapsed")] public int StageElapsed { get; set; }
    [JsonPropertyName("stageTotal")] public int StageTotal { get; set; }
    [JsonPropertyName("totalElapsed")] public int TotalElapsed { get; set; }
    [JsonPropertyName("tTarget")] public double TTarget { get; set; }
    [JsonPropertyName("tUnder")] public double TUnder { get; set; }
    [JsonPropertyName("tOver")] public double TOver { get; set; }
    [JsonPropertyName("tHeater")] public double THeater { get; set; }
    [JsonPropertyName("tRecirc")] public double TRecirc { get; set; }
    [JsonPropertyName("powerPct")] public int PowerPct { get; set; }
    [JsonPropertyName("heaterOn")] public bool HeaterOn { get; set; }
}
