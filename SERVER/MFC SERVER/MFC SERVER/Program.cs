using System;
using System.Buffers;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Threading;
using System.Threading.Tasks;
using MySqlConnector;

// =====================
// 설정
// =====================
static class Config
{
    public static readonly IPEndPoint Listen = new IPEndPoint(IPAddress.Loopback, 5000);
    public static readonly IPEndPoint Backend = new IPEndPoint(IPAddress.Loopback, 5100);

    public const int IdleTimeoutMs = 30_000;

    public const string MySqlConnStr =
        "Server=127.0.0.1;Port=3306;Database=firedb;User ID=root;Password=1234;SslMode=None;";

    public const string ConnLogTable = "proxy_conn_log";           // 트래픽 통계
    public const string DetectTable = "proxy_detection_result";   // 응답 JSON 저장
}

// =====================
// DB
// =====================
static class DbLogger
{
    private static bool _ready;

    public static async Task InitAsync()
    {
        try
        {
            await using var conn = new MySqlConnection(Config.MySqlConnStr);
            await conn.OpenAsync();

            string connTbl = $@"
CREATE TABLE IF NOT EXISTS `{Config.ConnLogTable}`(
  `id` BIGINT PRIMARY KEY AUTO_INCREMENT,
  `ts` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  `client_ip` VARCHAR(64),
  `client_port` INT,
  `bytes_from_client` BIGINT,
  `bytes_from_server` BIGINT
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;";

            string detTbl = $@"
CREATE TABLE IF NOT EXISTS `{Config.DetectTable}`(
  `id` BIGINT PRIMARY KEY AUTO_INCREMENT,
  `ts` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  `client_ip` VARCHAR(64),
  `client_port` INT,

  `class` VARCHAR(32),
  `classes_json` JSON NULL,
  `confidence` DOUBLE,
  `is_fire` TINYINT(1),
  `log_csv` TEXT,
  `prob_fire` DOUBLE,
  `prob_normal` DOUBLE,
  `received_bytes` BIGINT,
  `saved_image` TEXT,
  `threshold` DOUBLE,

  `raw_json` JSON NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;";

            await new MySqlCommand(connTbl, conn).ExecuteNonQueryAsync();
            await new MySqlCommand(detTbl, conn).ExecuteNonQueryAsync();

            _ready = true;
            Console.WriteLine("[DB] init ok");
        }
        catch (Exception ex)
        {
            Console.WriteLine("[DB] init fail: " + ex.Message);
            _ready = false;
        }
    }

    public static async Task LogConnAsync(string ip, int port, long c2s, long s2c)
    {
        if (!_ready) return;
        try
        {
            await using var conn = new MySqlConnection(Config.MySqlConnStr);
            await conn.OpenAsync();
            var cmd = new MySqlCommand($@"
INSERT INTO `{Config.ConnLogTable}`
(client_ip, client_port, bytes_from_client, bytes_from_server)
VALUES (@ip, @port, @c2s, @s2c);", conn);
            cmd.Parameters.AddWithValue("@ip", ip);
            cmd.Parameters.AddWithValue("@port", port);
            cmd.Parameters.AddWithValue("@c2s", c2s);
            cmd.Parameters.AddWithValue("@s2c", s2c);
            await cmd.ExecuteNonQueryAsync();
        }
        catch (Exception ex) { Console.WriteLine("[DB] conn insert fail: " + ex.Message); }
    }

    public static async Task LogDetectionAsync(string ip, int port, Detection dto, string rawJson)
    {
        if (!_ready || dto is null) return;
        try
        {
            await using var conn = new MySqlConnection(Config.MySqlConnStr);
            await conn.OpenAsync();
            var cmd = new MySqlCommand($@"
INSERT INTO `{Config.DetectTable}`
(client_ip, client_port, `class`, classes_json, confidence, is_fire, log_csv,
 prob_fire, prob_normal, received_bytes, saved_image, `threshold`, raw_json)
VALUES
(@ip,@port,@class,@classes,@conf,@is_fire,@log,
 @p_fire,@p_norm,@recv,@img,@th,@raw);", conn);

            cmd.Parameters.AddWithValue("@ip", ip);
            cmd.Parameters.AddWithValue("@port", port);
            cmd.Parameters.AddWithValue("@class", dto.Class ?? (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@classes", (object?)dto.ClassesJson ?? DBNull.Value);
            cmd.Parameters.AddWithValue("@conf", dto.Confidence ?? (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@is_fire", dto.IsFire.HasValue ? (dto.IsFire.Value ? 1 : 0) : (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@log", dto.LogCsv ?? (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@p_fire", dto.ProbFire ?? (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@p_norm", dto.ProbNormal ?? (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@recv", dto.ReceivedBytes ?? (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@img", dto.SavedImage ?? (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@th", dto.Threshold ?? (object)DBNull.Value);
            cmd.Parameters.AddWithValue("@raw", rawJson ?? "");
            await cmd.ExecuteNonQueryAsync();
        }
        catch (Exception ex) { Console.WriteLine("[DB] detect insert fail: " + ex.Message); }
    }
}

// =====================
// DTO (서버 JSON 스키마)
// =====================
sealed class Detection
{
    [JsonPropertyName("class")] public string? Class { get; set; }
    [JsonPropertyName("classes")] public string[]? Classes { get; set; }
    [JsonIgnore] public string? ClassesJson => Classes is null ? null : JsonSerializer.Serialize(Classes);

    [JsonPropertyName("confidence")] public double? Confidence { get; set; }
    [JsonPropertyName("is_fire")] public bool? IsFire { get; set; }
    [JsonPropertyName("log_csv")] public string? LogCsv { get; set; }
    [JsonPropertyName("received_bytes")] public long? ReceivedBytes { get; set; }
    [JsonPropertyName("saved_image")] public string? SavedImage { get; set; }
    [JsonPropertyName("threshold")] public double? Threshold { get; set; }

    [JsonPropertyName("probs")] public JsonElement Probs { get; set; }
    [JsonIgnore]
    public double? ProbFire =>
        Probs.ValueKind == JsonValueKind.Object && Probs.TryGetProperty("fire", out var v) ?
        (v.TryGetDouble(out var d) ? d : null) : null;
    [JsonIgnore]
    public double? ProbNormal =>
        Probs.ValueKind == JsonValueKind.Object && Probs.TryGetProperty("normal", out var v) ?
        (v.TryGetDouble(out var d) ? d : null) : null;
}

// =====================
// 터널 (한 연결 처리)
// =====================
sealed class Tunnel : IAsyncDisposable
{
    private readonly TcpClient _client;
    private readonly TcpClient _upstream = new TcpClient();
    private readonly CancellationTokenSource _cts = new();
    private readonly System.Timers.Timer _idleTimer;

    private long _bytesFromClient;
    private long _bytesFromServer;

    private readonly string _clientIp;
    private readonly int _clientPort;

    private int _finishedOnce = 0; // 중복 마무리 방지

    public Tunnel(TcpClient client)
    {
        _client = client;
        _client.NoDelay = true;

        var ep = (IPEndPoint?)client.Client.RemoteEndPoint;
        _clientIp = ep?.Address.ToString() ?? "?";
        _clientPort = ep?.Port ?? 0;

        _idleTimer = new System.Timers.Timer(Config.IdleTimeoutMs) { AutoReset = false };
        _idleTimer.Elapsed += (_, __) => _cts.Cancel();
        _idleTimer.Start();
    }

    public async Task RunAsync()
    {
        try
        {
            _upstream.NoDelay = true;
            await _upstream.ConnectAsync(Config.Backend.Address, Config.Backend.Port);

            using NetworkStream c2s = _client.GetStream();
            using NetworkStream s2c = _upstream.GetStream();

            // 요청은 저장하지 않고 그대로 전달
            var a = PumpAsync(c2s, s2c, fromClient: true, _cts.Token);
            // 응답만 탭/저장
            var b = TapResponsesLoopAsync(s2c, c2s, _cts.Token);

            await Task.WhenAny(a, b);
            _cts.Cancel();
            try { await Task.WhenAll(a, b); } catch { }
        }
        catch (OperationCanceledException) { }
        catch (Exception ex) { Console.WriteLine($"[Tunnel] error: {ex.Message}"); }
        finally
        {
            // ⚠️ 여기서는 FinishAsync 호출하지 않음 (DisposeAsync에서 단 1회 실행)
        }
    }

    private async Task PumpAsync(NetworkStream src, NetworkStream dst, bool fromClient, CancellationToken ct)
    {
        byte[] buf = ArrayPool<byte>.Shared.Rent(64 * 1024);
        try
        {
            while (!ct.IsCancellationRequested)
            {
                int n = await src.ReadAsync(buf, 0, buf.Length, ct);
                if (n <= 0) break;

                _idleTimer.Stop(); _idleTimer.Start();

                await dst.WriteAsync(buf.AsMemory(0, n), ct);
                if (fromClient) _bytesFromClient += n;
                else _bytesFromServer += n;
            }
        }
        finally { ArrayPool<byte>.Shared.Return(buf); }
    }

    // 서버 응답을 반복적으로 탭 (Content-Length 기반)
    private async Task TapResponsesLoopAsync(NetworkStream src, NetworkStream dst, CancellationToken ct)
    {
        while (!ct.IsCancellationRequested)
        {
            // 1) 헤더
            byte[] hdr = await ReadHeadersAsync(src, ct);
            if (hdr.Length == 0) break;

            string header = Encoding.ASCII.GetString(hdr);
            if (!header.StartsWith("HTTP/", StringComparison.OrdinalIgnoreCase))
            {
                // 요청이 섞인 경우: 저장 없이 전달하고 종료
                await dst.WriteAsync(hdr, ct);
                _bytesFromServer += hdr.Length;
                await PumpAsync(src, dst, fromClient: false, ct);
                break;
            }

            string contentType = GetHeaderValue(header, "Content-Type");
            int contentLen = ParseContentLength(header);

            // 2) 바디
            byte[] body = Array.Empty<byte>();
            if (contentLen > 0)
            {
                body = new byte[contentLen];
                int off = 0;
                while (off < contentLen)
                {
                    int n = await src.ReadAsync(body, off, contentLen - off, ct);
                    if (n <= 0) break;
                    off += n;
                    _idleTimer.Stop(); _idleTimer.Start();
                }
            }

            // 3) application/json이면 DTO로 파싱해 저장
            try
            {
                if (!string.IsNullOrEmpty(contentType) &&
                    contentType.StartsWith("application/json", StringComparison.OrdinalIgnoreCase) &&
                    body.Length > 0)
                {
                    var json = Encoding.UTF8.GetString(body);
                    var dto = JsonSerializer.Deserialize<Detection>(json);
                    if (dto != null)
                    {
                        await DbLogger.LogDetectionAsync(_clientIp, _clientPort, dto, json);
                        Console.WriteLine($"[DETECT] {_clientIp}:{_clientPort} class={dto.Class} conf={dto.Confidence} is_fire={dto.IsFire}");
                    }
                }
            }
            catch (Exception ex)
            {
                Console.WriteLine("[Tap] json parse/log fail: " + ex.Message);
            }

            // 4) 그대로 클라이언트로 전달
            await dst.WriteAsync(hdr, ct);
            if (body.Length > 0) await dst.WriteAsync(body, ct);

            _bytesFromServer += hdr.Length + body.Length;
            // keep-alive면 다음 응답 계속
        }
    }

    // ---- 유틸: 헤더 읽기
    private static async Task<byte[]> ReadHeadersAsync(NetworkStream src, CancellationToken ct)
    {
        using var ms = new MemoryStream();
        int state = 0; // \r\n\r\n
        byte[] one = new byte[1];
        while (true)
        {
            int n = await src.ReadAsync(one, 0, 1, ct);
            if (n <= 0) break;
            ms.WriteByte(one[0]);

            state = state switch
            {
                0 when one[0] == (byte)'\r' => 1,
                1 when one[0] == (byte)'\n' => 2,
                2 when one[0] == (byte)'\r' => 3,
                3 when one[0] == (byte)'\n' => 4,
                _ when one[0] == (byte)'\r' => 1,
                _ => 0
            };
            if (state == 4) break;

            if (ms.Length > 64 * 1024) throw new InvalidOperationException("Header too large");
        }
        return ms.ToArray();
    }

    private static int ParseContentLength(string headers)
    {
        string v = GetHeaderValue(headers, "Content-Length");
        return int.TryParse(v, out var len) ? Math.Max(0, len) : 0;
    }

    private static string GetHeaderValue(string headers, string key)
    {
        int idx = headers.IndexOf(key + ":", StringComparison.OrdinalIgnoreCase);
        if (idx < 0) return null;
        int lineEnd = headers.IndexOf('\n', idx);
        if (lineEnd < 0) lineEnd = headers.Length;
        return headers.Substring(idx + key.Length + 1, lineEnd - (idx + key.Length + 1)).Trim();
    }

    private async Task FinishAsync()
    {
        // 중복 방지
        if (Interlocked.Exchange(ref _finishedOnce, 1) == 1) return;

        try
        {
            _idleTimer.Stop();
            _cts.Cancel();
            _client.Close();
            _upstream.Close();
        }
        catch { /* ignore */ }

        await DbLogger.LogConnAsync(_clientIp, _clientPort, _bytesFromClient, _bytesFromServer);
        Console.WriteLine($"[LOG] {_clientIp}:{_clientPort} c2s={_bytesFromClient} s2c={_bytesFromServer}");
    }

    public async ValueTask DisposeAsync()
    {
        await FinishAsync();       // ✅ 단 한 번만 실행
        _idleTimer.Dispose();
        _cts.Dispose();
        _client.Dispose();
        _upstream.Dispose();
    }
}

// =====================
// 메인
// =====================
class Program
{
    static async Task Main()
    {
        Console.Title = "C# TCP Proxy - store detection JSON (server->client)";

        await DbLogger.InitAsync();

        var listener = new TcpListener(Config.Listen);
        listener.Server.SetSocketOption(SocketOptionLevel.Socket, SocketOptionName.ReuseAddress, true);
        listener.Start();

        Console.WriteLine($"Listening {Config.Listen} -> backend {Config.Backend}");
        Console.WriteLine("종료: Ctrl+C");

        using var kill = new CancellationTokenSource();
        Console.CancelKeyPress += (_, e) => { e.Cancel = true; kill.Cancel(); };

        try
        {
            while (!kill.IsCancellationRequested)
            {
                var client = await listener.AcceptTcpClientAsync(kill.Token);
                _ = Task.Run(async () =>
                {
                    await using var t = new Tunnel(client);
                    await t.RunAsync();
                });
            }
        }
        catch (OperationCanceledException) { }
        finally
        {
            listener.Stop();
        }
    }
}
