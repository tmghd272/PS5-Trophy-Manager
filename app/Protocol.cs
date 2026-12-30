using System;
using System.Buffers;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

namespace TrophyManager
{
    // Protocol commands

    // Protocol commands
    public enum Command : byte
    {
        Ping = 0x01,
        ListDir = 0x03,
        DeleteFile = 0x05,
        StartUpload = 0x10,
        UploadChunk = 0x11,
        EndUpload = 0x12,
        DownloadFile = 0x13,
        GetRunningApps = 0x36,
        KillApp = 0x37,
        LaunchGame = 0x44,
        
        // New features (ps5upload-style)

        // Save manager (garlic-savemgr style)

        // App Manager v2

        // Trophy viewer (NpTrophy V2) — read-only listing + icons
        TrophyList = 0x80,
        TrophyIcon = 0x81,
        TrophyUnlock = 0x82,

    }

    // Protocol responses
    public enum Response : byte
    {
        Ok = 0x01,
        Error = 0x02,
        Data = 0x03,
        Ready = 0x04,
        Progress = 0x05
    }

    public class PS5Protocol : IDisposable
    {
        private const int MaxSocketWriteBytes = 4 * 1024 * 1024;
        private TcpClient? _client;
        private NetworkStream? _stream;
        private const int BufferSize = 16 * 1024 * 1024; // 16MB buffer - matches payload socket buffers for maximum throughput
        private readonly SemaphoreSlim _commandLock = new SemaphoreSlim(1, 1); // Serialize all command-response cycles to prevent protocol desync

        public bool IsConnected => _client != null && _stream != null && _client.Connected;

        
        public string LastError { get; private set; } = "";

        /// <summary>The port this connection actually landed on.</summary>
        public int Port { get; private set; } = 9113;

        public async Task<bool> ConnectAsync(string ipAddress, int port = 9113, CancellationToken ct = default)
        {
            // A wedged payload keeps its listener alive in the kernel — TCP
            // connect completes but nothing ever answers. Verify each
            // candidate with a bounded PING, then scan the fallback ports the
            // server binds when 9113 is held by a dead process.
            // If the TCP connect itself times out the host is unreachable —
            // every other port will fail identically, so bail immediately
            // instead of hanging ~30s on a wrong IP.
            var ports = new List<int> { port };
            // Server falls back up to +30 ports when the base port is held by
            // a wedged instance — scan the whole range, not just 9113-9118.
            for (int p = 9113; p <= 9143; p++)
                if (!ports.Contains(p)) ports.Add(p);

            // Probe ALL ports in parallel — a wedged payload accepts TCP but
            // never answers PING, and probing serially wastes ~3s per dead port.
            var probes = ports.Select(p => ProbePortAsync(ipAddress, p, ct)).ToList();
            // the first port that answers wins; the rest close themselves
            TcpClient? winner = null; int winnerPort = 0;
            while (winner == null && probes.Count > 0)
            {
                var done = await Task.WhenAny(probes);
                probes.Remove(done);
                var (p, client) = await done;
                if (client != null) { winner = client; winnerPort = p; }
            }
            foreach (var late in probes)
                _ = late.ContinueWith(t => t.Result.client?.Dispose(), TaskContinuationOptions.OnlyOnRanToCompletion);
            if (winner == null) { Disconnect(); return false; }

            _client = winner;
            TrySetSocketBuffers(_client, 16 * 1024 * 1024);
            _stream = winner.GetStream();
            Port = winnerPort;
            return true;
        }

        /// <summary>
        /// Broadcasts a UDP discovery probe; the running payload answers
        /// "TROPHYMGR|&lt;port&gt;" with its real IP + bound port.
        /// Returns null when nothing answers within the timeout.
        /// </summary>
        public static async Task<(string ip, int port)?> DiscoverPS5Async(int timeoutMs = 2500, CancellationToken ct = default)
        {
            // The payload's discovery responder binds its UDP socket to the same
            // port number as its TCP listener, which is the first free port in
            // the takeover range 9113..9143 (a wedged instance keeps 9113, so the
            // live server may sit on a fallback). Probe the whole range.
            var discoveryPorts = Enumerable.Range(9113, 31).ToList();
            try
            {
                using var udp = new UdpClient();
                udp.EnableBroadcast = true;
                var probe = Encoding.ASCII.GetBytes("TROPHYMGR_DISCOVER");

                var targets = new List<IPEndPoint>();
                foreach (var dp in discoveryPorts)
                    targets.Add(new IPEndPoint(IPAddress.Broadcast, dp));
                // Subnet-directed broadcasts per local interface — plain
                // 255.255.255.255 is dropped by some routers/NICs.
                try
                {
                    foreach (var ni in System.Net.NetworkInformation.NetworkInterface.GetAllNetworkInterfaces())
                    {
                        var props = ni.GetIPProperties();
                        if (props == null || ni.OperationalStatus != System.Net.NetworkInformation.OperationalStatus.Up) continue;
                        foreach (var ua in props.UnicastAddresses)
                        {
                            if (ua.Address.AddressFamily != AddressFamily.InterNetwork || ua.IPv4Mask == null) continue;
                            var ip = ua.Address.GetAddressBytes();
                            var mask = ua.IPv4Mask.GetAddressBytes();
                            var bcast = new byte[4];
                            for (int i = 0; i < 4; i++) bcast[i] = (byte)(ip[i] | ~mask[i]);
                            var b = new IPAddress(bcast);
                            foreach (var dp in discoveryPorts)
                            {
                                var ep = new IPEndPoint(b, dp);
                                if (!targets.Any(t => t.Equals(ep))) targets.Add(ep);
                            }
                        }
                    }
                }
                catch { }

                foreach (var ep in targets)
                {
                    try { await udp.SendAsync(probe, probe.Length, ep); } catch { }
                }

                var deadline = DateTime.UtcNow + TimeSpan.FromMilliseconds(timeoutMs);
                while (DateTime.UtcNow < deadline)
                {
                    ct.ThrowIfCancellationRequested();
                    int remain = (int)(deadline - DateTime.UtcNow).TotalMilliseconds;
                    var recvTask = udp.ReceiveAsync();
                    var delayTask = Task.Delay(Math.Min(remain, 500), ct);
                    var done = await Task.WhenAny(recvTask, delayTask);
                    if (done == delayTask) continue;   // re-send window elapsed
                    var res = await recvTask;
                    string msg = Encoding.ASCII.GetString(res.Buffer);
                    var p = msg.Split('|');
                    if (p.Length >= 2 && p[0] == "TROPHYMGR" && int.TryParse(p[1], out int port))
                        return (res.RemoteEndPoint.Address.ToString(), port);
                }
                return null;
            }
            catch (OperationCanceledException) { throw; }
            catch { return null; }
        }

        public void Disconnect()
        {
            _stream?.Dispose();
            _client?.Dispose();
            _stream = null;
            _client = null;
        }

        private async Task SendCommandAsync(Command cmd, byte[]? data = null)
        {
            if (_stream == null) throw new InvalidOperationException("Not connected");

            byte[] header = new byte[5];
            header[0] = (byte)cmd;
            
            uint dataLen = data != null ? (uint)data.Length : 0;
            BitConverter.GetBytes(dataLen).CopyTo(header, 1);

            await _stream.WriteAsync(header, 0, 5);
            if (data != null && data.Length > 0)
            {
                await WriteSocketChunkedAsync(_stream, data, 0, data.Length, CancellationToken.None);
            }
        }

        private async Task<(Response response, byte[] data)> ReceiveResponseAsync(int timeoutMs = 120000)
        {
            if (_stream == null) throw new InvalidOperationException("Not connected");

            byte[] header = new byte[5];
            await ReadExactAsync(header, 5, timeoutMs);

            Response response = (Response)header[0];
            uint dataLen = BitConverter.ToUInt32(header, 1);

            byte[] data = new byte[dataLen];
            if (dataLen > 0)
            {
                await ReadExactAsync(data, (int)dataLen, timeoutMs);
            }

            return (response, data);
        }

        // NEW: Get list of running apps
        public async Task<(bool ok, string message)> LaunchGameAsync(string titleId)
        {
            await _commandLock.WaitAsync();
            try
            {
                await SendCommandAsync(Command.LaunchGame, Encoding.UTF8.GetBytes(titleId + "\0"));
                var (response, data) = await ReceiveResponseAsync(60000);
                return (response == Response.Ok, data == null ? "" : Encoding.UTF8.GetString(data).TrimEnd('\0'));
            }
            finally { _commandLock.Release(); }
        }

        public async Task<bool> KillAppAsync(string titleId)
        {
            await _commandLock.WaitAsync();
            try
            {
                await SendCommandAsync(Command.KillApp, Encoding.UTF8.GetBytes(titleId + "\0"));
                var (response, _) = await ReceiveResponseAsync(30000);
                return response == Response.Ok;
            }
            finally { _commandLock.Release(); }
        }

        public async Task<List<PS5RunningApp>> GetRunningAppsAsync()
        {
            var apps = new List<PS5RunningApp>();
            await _commandLock.WaitAsync();
            try
            {
                await SendCommandAsync(Command.GetRunningApps);
                var (response, data) = await ReceiveResponseAsync();

                if (response != Response.Data)
                    return apps;

                string responseStr = Encoding.UTF8.GetString(data);

                foreach (var line in responseStr.Split('\n'))
                {
                    if (string.IsNullOrWhiteSpace(line) || line == "No apps running")
                        continue;

                    var app = new PS5RunningApp();
                    foreach (var part in line.Split('|'))
                    {
                        var kv = part.Split('=', 2);
                        if (kv.Length != 2) continue;

                        switch (kv[0])
                        {
                            case "pid": int.TryParse(kv[1], out int pid); app.Pid = pid; break;
                            case "name": app.Name = kv[1]; break;
                            case "title_id": app.TitleId = kv[1]; break;
                            case "app_id": uint.TryParse(kv[1], out uint aid); app.AppId = aid; break;
                        }
                    }

                    if (!string.IsNullOrEmpty(app.TitleId))
                        apps.Add(app);
                }

                return apps;
            }
            catch
            {
                return apps;
            }
            finally
            {
                _commandLock.Release();
            }
        }

        // Trophy viewer — returns every registered trophy set with its raw
        // tropconf.json / tropmeta.json payloads and the per-user TRPTITLE.DAT
        // blob (empty when the user never earned anything in that set).
        public async Task<List<PS5TrophySet>> GetTrophyListAsync()
        {
            var sets = new List<PS5TrophySet>();
            await _commandLock.WaitAsync();
            try
            {
                await SendCommandAsync(Command.TrophyList);
                var (response, data) = await ReceiveResponseAsync(180000);
                if (response != Response.Data || data == null || data.Length < 2)
                    return sets;

                int off = 0;
                ushort count = BitConverter.ToUInt16(data, off); off += 2;

                string rdStr()
                {
                    int l = data[off]; off++;
                    string s = Encoding.UTF8.GetString(data, off, l); off += l;
                    return s;
                }
                byte[] rdBlob()
                {
                    uint l = BitConverter.ToUInt32(data, off); off += 4;
                    var b = new byte[l];
                    Array.Copy(data, off, b, 0, l); off += (int)l;
                    return b;
                }

                for (int i = 0; i < count; i++)
                {
                    var set = new PS5TrophySet
                    {
                        NpCommunicationId = rdStr(),
                        TitleId = rdStr(),
                        UserId = rdStr(),
                        UserName = rdStr(),
                        TropConfJson = rdBlob(),
                        TropMetaJson = rdBlob(),
                        TrpTitleData = rdBlob()
                    };
                    sets.Add(set);
                }
            }
            catch (Exception ex)
            {
                LastError = $"GetTrophyListAsync: {ex.GetType().Name}: {ex.Message}";
            }
            finally
            {
                _commandLock.Release();
            }
            return sets;
        }

        // Fetch a trophy PNG ("trop0000.png", "icon0_en-US.png", …) from a set's UCP.
        public async Task<byte[]?> GetTrophyIconAsync(string npwr, string entry)
        {
            await _commandLock.WaitAsync();
            try
            {
                byte[] req = Encoding.UTF8.GetBytes($"{npwr}|{entry}");
                await SendCommandAsync(Command.TrophyIcon, req);
                var (response, data) = await ReceiveResponseAsync();
                if (response != Response.Data || data == null || data.Length == 0)
                    return null;
                return data;
            }
            catch
            {
                return null;
            }
            finally
            {
                _commandLock.Release();
            }
        }

        // Trophy unlock — routed through the trophy daemon's debug API inside
        // the RUNNING game process (the daemon binds the commId from it).
        // spec: "unlock:<id|all>" or "lock:<id>". Returns daemon diagnostics.
        public async Task<(bool ok, string msg)> TrophyUnlockAsync(string spec)
        {
            await _commandLock.WaitAsync();
            try
            {
                await SendCommandAsync(Command.TrophyUnlock, Encoding.UTF8.GetBytes(spec + "\0"));
                var (response, data) = await ReceiveResponseAsync(spec == "unlock:all" ? 600000 : 120000);
                var msg = Encoding.UTF8.GetString(data ?? Array.Empty<byte>());
                return (response == Response.Data || response == Response.Ok, msg);
            }
            catch (Exception ex)
            {
                return (false, $"TrophyUnlockAsync: {ex.GetType().Name}: {ex.Message}");
            }
            finally
            {
                _commandLock.Release();
            }
        }

        public async Task<FileEntry[]> ListDirAsync(string path)
        {
            await _commandLock.WaitAsync();
            try
            {
                byte[] pathBytes = Encoding.UTF8.GetBytes(path + "\0");
                await SendCommandAsync(Command.ListDir, pathBytes);
                
                // Payload sends ONLY RESP_DATA - no RESP_OK after!
                var (response, data) = await ReceiveResponseAsync();

                if (response != Response.Data)
                {
                    return Array.Empty<FileEntry>();
                }

                using var ms = new MemoryStream(data);
                using var br = new BinaryReader(ms);

                int count = br.ReadInt32();
                
                // Handle empty directory
                if (count <= 0)
                {
                    return Array.Empty<FileEntry>();
                }
                
                var result = new FileEntry[count];

                for (int i = 0; i < count; i++)
                {
                    byte type = br.ReadByte();
                    ushort nameLen = br.ReadUInt16();
                    string name = Encoding.UTF8.GetString(br.ReadBytes(nameLen));
                    long size = br.ReadInt64();
                    long timestamp = br.ReadInt64();
                    int mode = br.ReadInt32();

                    // Clamp timestamp to valid DateTimeOffset range
                    DateTime dt;
                    try
                    {
                        if (timestamp < -62135596800 || timestamp > 253402300799)
                        {
                            dt = DateTime.Now; // Use current time for invalid timestamps
                        }
                        else
                        {
                            dt = DateTimeOffset.FromUnixTimeSeconds(timestamp).DateTime;
                        }
                    }
                    catch
                    {
                        dt = DateTime.Now;
                    }

                    result[i] = new FileEntry
                    {
                        Name = name,
                        IsDirectory = type == 1,
                        Size = size,
                        Timestamp = dt,
                        Permissions = mode
                    };
                }

                return result;
            }
            finally
            {
                _commandLock.Release();
            }
        }

        public async Task<bool> DeleteFileAsync(string path)
        {
            await _commandLock.WaitAsync();
            try
            {
                byte[] pathBytes = Encoding.UTF8.GetBytes(path + "\0");
                await SendCommandAsync(Command.DeleteFile, pathBytes);
                var (response, _) = await ReceiveResponseAsync();
                return response == Response.Ok;
            }
            finally
            {
                _commandLock.Release();
            }
        }

        public async Task<bool> UploadFileAsync(string localPath, string remotePath, IProgress<UploadProgress>? progress = null, CancellationToken cancellationToken = default, long chunkOffset = 0, long chunkSize = 0, Action? onReadyCallback = null)
        {
            // Hold the command lock for the ENTIRE transfer. Without this,
            // concurrent commands (fan/poll/status) interleave their frames
            // into the chunk byte stream, the payload reads a corrupted
            // data_len and hard-closes the socket mid-upload.
            await _commandLock.WaitAsync(cancellationToken);
            try
            {
                return await UploadFileCoreAsync(localPath, remotePath, progress, cancellationToken, chunkOffset, chunkSize, onReadyCallback);
            }
            finally
            {
                _commandLock.Release();
            }
        }

        private async Task<bool> UploadFileCoreAsync(string localPath, string remotePath, IProgress<UploadProgress>? progress, CancellationToken cancellationToken, long chunkOffset, long chunkSize, Action? onReadyCallback)
        {
            if (!File.Exists(localPath)) return false;
            long fileLen = new FileInfo(localPath).Length;

            // Determine actual upload size
            long uploadSize = chunkSize > 0 ? chunkSize : fileLen;

            // Send START_UPLOAD with optional chunk offset
            byte[] pathBytes = Encoding.UTF8.GetBytes(remotePath);
            byte[] startData = new byte[pathBytes.Length + 1 + 8 + 8]; // path + null + size + offset
            Array.Copy(pathBytes, 0, startData, 0, pathBytes.Length);
            BitConverter.GetBytes(fileLen).CopyTo(startData, pathBytes.Length + 1);
            BitConverter.GetBytes(chunkOffset).CopyTo(startData, pathBytes.Length + 9);

            await SendCommandAsync(Command.StartUpload, startData);
            var (response, responseData) = await ReceiveResponseAsync();

            // Debug logging
            OnProgressMessage?.Invoke($"[DEBUG] START_UPLOAD Response: {response} (Expected: {Response.Ready})");
            
            if (response != Response.Ready)
            {
                string serverMsg = responseData.Length > 0 ? Encoding.UTF8.GetString(responseData).TrimEnd('\0') : "";
                LastError = string.IsNullOrEmpty(serverMsg) ? $"START_UPLOAD rejected (response=0x{(byte)response:X2})" : serverMsg;
                OnProgressMessage?.Invoke($"[DEBUG] Upload failed - response=0x{(byte)response:X2} msg={serverMsg}");
                onReadyCallback?.Invoke(); // Signal even on failure so waiters don't deadlock
                return false;
            }
            
            // Signal that file is created/pre-allocated on PS5 (for parallel chunk synchronization)
            onReadyCallback?.Invoke();

            // Upload chunks - simple async approach
            long totalSent = 0;
            var startTime = DateTime.Now;
            double avgSpeed = 0;

            byte[][] sendBuffers = new byte[2][];
            sendBuffers[0] = ArrayPool<byte>.Shared.Rent(5 + BufferSize);
            sendBuffers[1] = ArrayPool<byte>.Shared.Rent(5 + BufferSize);
            
            try
            {
                // RandomAccess for chunked uploads to avoid disk I/O contention
                // when multiple workers read the same file. UNC paths go
                // through the NAS session via a seekable SMB stream.
                using (Stream fs = File.OpenRead(localPath))
                {
                    if (chunkOffset > 0)
                    {
                        fs.Seek(chunkOffset, SeekOrigin.Begin);
                    }
                    
                    int activeBufferIndex = 0;
                    long bytesRemaining = uploadSize;
                    int bytesRead = await fs.ReadAsync(sendBuffers[activeBufferIndex], 5, (int)Math.Min(BufferSize, bytesRemaining), cancellationToken);
                    int chunksSent = 0;
                    
                    while (bytesRemaining > 0 && bytesRead > 0)
                    {
                        if (_stream == null) return false;
                        if (cancellationToken.IsCancellationRequested) return false;
                        
                        byte[] writeBuffer = sendBuffers[activeBufferIndex];
                        writeBuffer[0] = (byte)Command.UploadChunk;
                        BitConverter.GetBytes((uint)bytesRead).CopyTo(writeBuffer, 1);
                        
                        long remainingAfterCurrent = bytesRemaining - bytesRead;
                        int nextBufferIndex = 1 - activeBufferIndex;
                        Task<int>? pendingReadTask = null;
                        if (remainingAfterCurrent > 0)
                        {
                            int nextReadLength = (int)Math.Min(BufferSize, remainingAfterCurrent);
                            pendingReadTask = fs.ReadAsync(sendBuffers[nextBufferIndex], 5, nextReadLength, cancellationToken);
                        }
                        
                        // FIX #6: Reduced timeout from 15 min to 3 min for faster failure detection
                        using var writeTimeout = new CancellationTokenSource(TimeSpan.FromMinutes(3));
                        using var linkedCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken, writeTimeout.Token);
                        
                        try
                        {
                            await WriteSocketChunkedAsync(_stream, writeBuffer, 0, 5 + bytesRead, linkedCts.Token);
                        }
                        catch (OperationCanceledException) when (writeTimeout.IsCancellationRequested)
                        {
                            if (pendingReadTask != null)
                            {
                                try { await pendingReadTask; } catch { }
                            }
                            return false;
                        }
                        
                        totalSent += bytesRead;
                        bytesRemaining -= bytesRead;
                        chunksSent++;
                        
                        if (chunksSent % 5 == 0 || bytesRemaining == 0)
                        {
                            var elapsed = DateTime.Now - startTime;
                            double currentSpeed = elapsed.TotalSeconds > 0 ? totalSent / elapsed.TotalSeconds : 0;
                            avgSpeed = currentSpeed;
                            
                            TimeSpan eta = currentSpeed > 0
                                ? TimeSpan.FromSeconds(bytesRemaining / currentSpeed)
                                : TimeSpan.Zero;

                            progress?.Report(new UploadProgress
                            {
                                BytesSent = chunkOffset + totalSent,
                                TotalBytes = fileLen,
                                SpeedBytesPerSecond = currentSpeed,
                                AverageSpeedBytesPerSecond = avgSpeed,
                                ElapsedTime = elapsed,
                                EstimatedTimeRemaining = eta,
                                CurrentFileName = Path.GetFileName(localPath)
                            });
                        }
                        
                        if (pendingReadTask == null)
                        {
                            break;
                        }
                        
                        activeBufferIndex = 1 - activeBufferIndex;
                        bytesRead = await pendingReadTask;
                    }
                }
            }
            finally
            {
                ArrayPool<byte>.Shared.Return(sendBuffers[0]);
                ArrayPool<byte>.Shared.Return(sendBuffers[1]);
            }

            // Send END_UPLOAD and wait for response
            // CRITICAL: Must wait for response to avoid protocol desync on chunked uploads
            try
            {
                await SendCommandAsync(Command.EndUpload);
                var (endResponse, endData) = await ReceiveResponseAsync();
                if (endResponse != Response.Ok)
                {
                    string endMsg = endData.Length > 0 ? Encoding.UTF8.GetString(endData).TrimEnd('\0') : "";
                    LastError = string.IsNullOrEmpty(endMsg) ? $"END_UPLOAD failed (response=0x{(byte)endResponse:X2})" : endMsg;
                    return false;
                }
                return true;
            }
            catch (Exception ex)
            {
                LastError = $"END_UPLOAD: {ex.Message}";
                return false; // Connection issue means upload failed
            }
        }

        public async Task<bool> DownloadFileAsync(string remotePath, string localPath, IProgress<UploadProgress>? progress = null, CancellationToken cancellationToken = default)
        {
            await _commandLock.WaitAsync();
            try
            {
                // Send download command (must include null terminator for C strlen())
                byte[] pathBytes = Encoding.UTF8.GetBytes(remotePath + "\0");
                await SendCommandAsync(Command.DownloadFile, pathBytes);
                
                // Receive response header (5 bytes: 1 response + 4 data_len)
                byte[] header = new byte[5];
                await ReadExactAsync(header, 5);
                
                Response response = (Response)header[0];
                uint dataLen = BitConverter.ToUInt32(header, 1);
                
                // Check if error response
                if (response == Response.Error)
                {
                    if (dataLen > 0)
                    {
                        byte[] errorMsg = new byte[dataLen];
                        await ReadExactAsync(errorMsg, (int)dataLen);
                    }
                    return false;
                }
                
                // Expecting RESP_DATA with 8-byte file size
                if (response != Response.Data || dataLen != 8)
                {
                    return false;
                }
                
                // Read file size (8 bytes)
                byte[] sizeBytes = new byte[8];
                await ReadExactAsync(sizeBytes, 8);
                long fileSize = BitConverter.ToInt64(sizeBytes, 0);
                
                // Double-buffered download: overlap network reads with disk writes
                using var fs = new FileStream(localPath, FileMode.Create, FileAccess.Write, FileShare.None, BufferSize);

                byte[] bufA = ArrayPool<byte>.Shared.Rent(BufferSize);
                byte[] bufB = ArrayPool<byte>.Shared.Rent(BufferSize);
                try
                {
                    long totalReceived = 0;
                    var startTime = DateTime.Now;
                    int activeBuffer = 0;

                    int toRead = (int)Math.Min(BufferSize, fileSize - totalReceived);
                    int received = await _stream!.ReadAsync(bufA, 0, toRead, cancellationToken);

                    while (received > 0 && totalReceived < fileSize)
                    {
                        if (cancellationToken.IsCancellationRequested) return false;

                        byte[] writeBuf = activeBuffer == 0 ? bufA : bufB;
                        byte[] readBuf = activeBuffer == 0 ? bufB : bufA;
                        int writeLen = received;

                        long afterWrite = totalReceived + writeLen;
                        long remaining = fileSize - afterWrite;

                        Task writeTask = fs.WriteAsync(writeBuf, 0, writeLen, cancellationToken);
                        Task<int>? readTask = null;
                        if (remaining > 0)
                        {
                            int nextRead = (int)Math.Min(BufferSize, remaining);
                            readTask = _stream.ReadAsync(readBuf, 0, nextRead, cancellationToken);
                        }

                        await writeTask;
                        totalReceived = afterWrite;

                        if (totalReceived % (5 * 1024 * 1024) < BufferSize || totalReceived == fileSize)
                        {
                            var elapsed = DateTime.Now - startTime;
                            double speed = elapsed.TotalSeconds > 0 ? totalReceived / elapsed.TotalSeconds : 0;

                            progress?.Report(new UploadProgress
                            {
                                BytesSent = totalReceived,
                                TotalBytes = fileSize,
                                SpeedBytesPerSecond = speed,
                                AverageSpeedBytesPerSecond = speed,
                                ElapsedTime = elapsed,
                                EstimatedTimeRemaining = speed > 0 ? TimeSpan.FromSeconds((fileSize - totalReceived) / speed) : TimeSpan.Zero,
                                CurrentFileName = Path.GetFileName(localPath)
                            });
                        }

                        if (readTask == null) break;
                        received = await readTask;
                        if (received == 0) break;
                        activeBuffer = 1 - activeBuffer;
                    }

                    return totalReceived == fileSize;
                }
                finally
                {
                    ArrayPool<byte>.Shared.Return(bufA);
                    ArrayPool<byte>.Shared.Return(bufB);
                }
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine($"Download error: {ex.Message}");
                return false;
            }
            finally
            {
                _commandLock.Release();
            }
        }

        public void Dispose()
        {
            Disconnect();
        }

        /// <summary>TCP-connect + one bounded PING on a single port. Returns the
        /// live socket on success so the caller can keep using it.</summary>
        // Whether the payload answers right now, over a connection of its own.
        public static async Task<bool> AliveAsync(string ip, int port)
        {
            try
            {
                var (_, client) = await ProbePortAsync(ip, port, CancellationToken.None);
                client?.Dispose();
                return client != null;
            }
            catch { return false; }
        }

        private static async Task<(int port, TcpClient? client)> ProbePortAsync(
            string ipAddress, int port, CancellationToken ct)
        {
            TcpClient? c = null;
            try
            {
                c = new TcpClient { NoDelay = true, LingerState = new System.Net.Sockets.LingerOption(false, 0) };
                var connectTask = c.ConnectAsync(ipAddress, port);
                if (await Task.WhenAny(connectTask, Task.Delay(2000, ct)) != connectTask)
                { c.Dispose(); return (port, null); }
                await connectTask;
                if (!c.Connected) { c.Dispose(); return (port, null); }

                var s = c.GetStream();
                byte[] ping = { (byte)Command.Ping, 0, 0, 0, 0 };
                using var probe = new CancellationTokenSource(2000);
                using var linked = CancellationTokenSource.CreateLinkedTokenSource(probe.Token, ct);
                await s.WriteAsync(ping, linked.Token);
                // Read the FULL framed response (5-byte header + payload) —
                // PING answers "PONG" (4 bytes); leaving them in the stream
                // desyncs every subsequent command.
                var hdr = new byte[5];
                int got = 0;
                while (got < 5)
                {
                    int n = await s.ReadAsync(hdr, got, 5 - got, linked.Token);
                    if (n == 0) break;
                    got += n;
                }
                uint payloadLen = got == 5 ? BitConverter.ToUInt32(hdr, 1) : 0;
                var body = new byte[payloadLen];
                got = 0;
                while (got < payloadLen)
                {
                    int n = await s.ReadAsync(body, got, (int)payloadLen - got, linked.Token);
                    if (n == 0) break;
                    got += n;
                }
                if (hdr[0] == (byte)Response.Ok && got == payloadLen) return (port, c);
                c.Close(); c.Dispose();
                return (port, null);
            }
            catch
            {
                c?.Dispose();
                return (port, null);
            }
        }

        // macOS caps SO_SNDBUF/SO_RCVBUF at kern.ipc.maxsockbuf (8MB default).
        // setsockopt above the cap returns ENOBUFS — clamp down until it sticks.
        private static void TrySetSocketBuffers(TcpClient client, int desired)
        {
            for (int sz = desired; sz >= 1 * 1024 * 1024; sz >>= 1)
            {
                try { client.ReceiveBufferSize = sz; client.SendBufferSize = sz; return; }
                catch (SocketException) { }
            }
        }

        private static async Task WriteSocketChunkedAsync(NetworkStream stream, byte[] buffer, int offset, int count, CancellationToken ct)
        {
            while (count > 0)
            {
                int n = Math.Min(count, MaxSocketWriteBytes);
                await stream.WriteAsync(buffer, offset, n, ct);
                offset += n;
                count -= n;
            }
        }

        private async Task ReadExactAsync(byte[] buffer, int count, int timeoutMs = 120000)
        {
            if (_stream == null) throw new InvalidOperationException("Not connected");

            int offset = 0;
            using var cts = new CancellationTokenSource(timeoutMs);
            
            try
            {
                while (offset < count)
                {
                    int read = await _stream.ReadAsync(buffer, offset, count - offset, cts.Token);
                    if (read == 0)
                    {
                        // Give PS5 a moment to recover before declaring connection dead
                        await Task.Delay(100);
                        read = await _stream.ReadAsync(buffer, offset, count - offset, cts.Token);
                        if (read == 0) throw new IOException("Connection closed");
                    }
                    offset += read;
                }
            }
            catch (OperationCanceledException)
            {
                throw new TimeoutException("Read timeout");
            }
        }

        public event Action<string>? OnProgressMessage;

    }

    public class FileEntry
    {
        public string Name { get; set; } = "";
        public bool IsDirectory { get; set; }
        public long Size { get; set; }
        public DateTime Timestamp { get; set; }
        public int Permissions { get; set; }
    }

    public class UploadProgress
    {
        public long BytesSent { get; set; }
        public long TotalBytes { get; set; }
        public double SpeedBytesPerSecond { get; set; }
        public double AverageSpeedBytesPerSecond { get; set; }
        public TimeSpan ElapsedTime { get; set; }
        public TimeSpan EstimatedTimeRemaining { get; set; }
        public string CurrentFileName { get; set; } = "";
        
    }

    // Running app info
    public class PS5RunningApp
    {
        public int Pid { get; set; }
        public string Name { get; set; } = "";
        public string TitleId { get; set; } = "";
        public uint AppId { get; set; }
    }

    // One registered trophy set: raw UCP payloads + per-user TRPTITLE.DAT.
    public class PS5TrophySet : System.ComponentModel.INotifyPropertyChanged
    {
        public string NpCommunicationId { get; set; } = "";
        public string TitleId { get; set; } = "";      // empty when npbind map misses
        public string UserId { get; set; } = "";       // uid that owns TRPTITLE.DAT
        public byte[] TropConfJson { get; set; } = Array.Empty<byte>();
        public byte[] TropMetaJson { get; set; } = Array.Empty<byte>();
        public byte[] TrpTitleData { get; set; } = Array.Empty<byte>();

        public List<PS5Trophy> Trophies { get; } = new();
        // the trophies the set's trophy file on the console has; empty until it is read
        public HashSet<int> InFile { get; } = new();

        // Parsed from TRPTITLE.DAT (client-side T2PD parse). StateKnown=false
        // → show honest "—"; UnlockMask bit i = trophy id i (LSB-first).
        public byte[] UnlockMask { get; set; } = Array.Empty<byte>();
        public bool StateKnown { get; set; }
        public int EarnedFallback { get; set; } = -1;   // count known, flags unknown

        private string _gameName = "";
        public string GameName
        {
            get => _gameName;
            set { _gameName = value; PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(GameName))); }
        }

        private Avalonia.Media.IImage? _icon;
        public Avalonia.Media.IImage? Icon
        {
            get => _icon;
            set { _icon = value; PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(Icon))); }
        }

        public int EarnedCount => StateKnown
            ? Trophies.Count(t => t.IsUnlocked)
            : EarnedFallback >= 0 ? EarnedFallback : Trophies.Count(t => t.IsUnlocked);
        public int TotalCount => Trophies.Count;
        public bool IsPs4 { get; set; }
        public bool NoData { get; set; }   // no trophy files on the console (after a reset, or never played)
        public string Platform => IsPs4 ? "PS4" : "PS5";
        // PS5 tag: white with black lettering; PS4: black with a white edge.
        public Avalonia.Media.IBrush TagBackground => new Avalonia.Media.SolidColorBrush(Avalonia.Media.Color.Parse(IsPs4 ? "#000000" : "#FFFFFF"));
        public Avalonia.Media.IBrush TagForeground => new Avalonia.Media.SolidColorBrush(Avalonia.Media.Color.Parse(IsPs4 ? "#FFFFFF" : "#000000"));
        public string UserName { get; set; } = "";
        public string UserIdDisplay => string.IsNullOrEmpty(UserName)
            ? (string.IsNullOrEmpty(UserId) ? "" : $"👤 {UserId}")
            : $"👤 {UserName}";
        // Counts from the console's own record; they win over the trophy file.
        public int? ConsoleEarned { get; set; }
        public int ConsoleTotal { get; set; }
        public int? TrackerEarned { get; set; }     // as last read from the console's summary
        // PS5 lists count what the trophy file marks, like the web panel
        public int ShownEarned => !IsPs4 && StateKnown ? EarnedCount : ConsoleEarned ?? EarnedCount;
        public int ShownTotal => !IsPs4 && TotalCount > 0 ? TotalCount : ConsoleEarned != null ? ConsoleTotal : TotalCount;
        public string ProgressDisplay => ShownTotal == 0 ? "—"
            : ConsoleEarned != null || StateKnown ? $"{ShownEarned}/{ShownTotal}" : $"—/{ShownTotal}";

        public void RefreshProgress()
        {
            PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(ProgressDisplay)));
            PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(ListDisplay)));
        }

        // the console's saved count and percentage for this game
        public (int Earned, int Percent) Record { get; set; }
        public string ListDisplay => ProgressDisplay + (Percent is { } p ? $" {p}%" : "");
        // The percentage the console shows: bronze 15, silver 30, gold 90 points,
        // the platinum left out. Without every grade, the console's own saved number.
        private int? Percent
        {
            get
            {
                if (ShownEarned == 0 || (ConsoleEarned == null && !StateKnown)) return null;
                static int Points(string g) => g switch { "B" => 15, "S" => 30, "G" => 90, _ => 0 };
                if (Trophies.Count > 0 && Trophies.All(t => t.StateKnown && t.Grade.Length > 0))
                {
                    int all = Trophies.Sum(t => Points(t.Grade));
                    return all > 0 ? Trophies.Where(t => t.IsUnlocked).Sum(t => Points(t.Grade)) * 100 / all : null;
                }
                return Record.Earned == ShownEarned && Record.Percent > 0 ? Record.Percent : null;
            }
        }

        public event System.ComponentModel.PropertyChangedEventHandler? PropertyChanged;
    }

    // One trophy definition merged with (optional) per-user unlock state.
    public class PS5Trophy : System.ComponentModel.INotifyPropertyChanged
    {
        public int Id { get; set; }                    // index → icon "trop%04d.png"
        public string Name { get; set; } = "";
        public string Detail { get; set; } = "";
        public string Grade { get; set; } = "";        // B/S/G/P
        public bool Hidden { get; set; }
        // like on the console, a hidden trophy stays covered until it is unlocked
        public static bool ShowHidden { get; set; }
        private bool Concealed => Hidden && !ShowHidden && !(StateKnown && IsUnlocked);
        public string ShownName => Concealed ? "Hidden trophy" : Name;
        public string ShownDetail => Concealed ? "" : Detail;

        // Every word of the search has to fit. Grades and lock states match only
        // themselves, so "locked" does not also find "unlocked".
        public bool Matches(string search)
        {
            var date = UnlockedTime?.ToString("MM/dd/yyyy, hh:mm:ss tt", System.Globalization.CultureInfo.InvariantCulture) ?? "";
            var text = $"{ShownName}\n{ShownDetail}\n{GroupDisplay}\n{(IsUnlocked ? date : "")}".ToLowerInvariant();
            foreach (var word in search.ToLowerInvariant().Split(' ', StringSplitOptions.RemoveEmptyEntries))
            {
                bool ok = word switch
                {
                    "lock" or "locked" => StateKnown && !IsUnlocked,
                    "unlock" or "unlocked" => StateKnown && IsUnlocked,
                    "platinum" or "gold" or "silver" or "bronze" => GradeDisplay.ToLowerInvariant() == word,
                    _ => text.Contains(word),
                };
                if (!ok) return false;
            }
            return true;
        }
        public Avalonia.Media.IImage? ShownIcon => Concealed ? null : Icon;
        public string GroupId { get; set; } = "";      // "default" or dlc group
        public bool IsUnlocked { get; set; }
        public bool StateKnown { get; set; }         // false until TRPTITLE.DAT format is parsed
        public DateTime? UnlockedTime { get; set; }

        public string GradeDisplay => Grade switch
        {
            "P" => "Platinum",
            "G" => "Gold",
            "S" => "Silver",
            "B" => "Bronze",
            _ => ""
        };
        public Avalonia.Media.IBrush GradeBrush => Grade switch
        {
            "P" => new Avalonia.Media.SolidColorBrush(Avalonia.Media.Color.Parse("#7FD4FF")),
            "G" => new Avalonia.Media.SolidColorBrush(Avalonia.Media.Color.Parse("#FFD24A")),
            "S" => new Avalonia.Media.SolidColorBrush(Avalonia.Media.Color.Parse("#C0C0C0")),
            "B" => new Avalonia.Media.SolidColorBrush(Avalonia.Media.Color.Parse("#CD7F32")),
            _ => new Avalonia.Media.SolidColorBrush(Avalonia.Media.Color.Parse("#6C757D"))
        };
        public string? ReadOnlyState { get; set; }   // PS4 lists
        // unlocked in the game's data, but left out of the console's count
        public bool NotCounted { get; set; }
        // how far a trophy that counts up is, like the console shows it
        private (long Got, long Of) _progress;
        public void SetProgress(long got, long of)
        {
            _progress = (Math.Min(got, of), of);
            PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(ProgressDisplay)));
            PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(HasProgress)));
        }
        public bool HasProgress => _progress.Of > 0 && StateKnown && !IsUnlocked && !Concealed;
        public string ProgressDisplay => HasProgress ? $"Progress: {_progress.Got * 100 / _progress.Of}% ({_progress.Got}/{_progress.Of})" : "";
        public string StateDisplay => NotCounted ? "Locked" : NotOnConsole ? "Not on console" : !StateKnown
            ? ReadOnlyState ?? "—"
            : IsUnlocked
                ? "Unlocked" + (UnlockedTime is { } at ? "\n" + at.ToString("MM/dd/yyyy, hh:mm:ss tt", System.Globalization.CultureInfo.InvariantCulture) : "")
                : "Locked";
        private string _section = "";          // empty for games without sections
        public string GroupDisplay
        {
            get => _section;
            set
            {
                if (_section == value) return;
                _section = value;
                PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(GroupDisplay)));
                PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(HasSection)));
            }
        }
        public bool HasSection => _section.Length > 0;
        public bool NotOnConsole { get; set; }      // file says earned, console does not
        // counted by the console, but the installed game is too old to have it
        public bool NeedsUpdate { get; set; }
        public bool CanUnlock => GameRunning && !NeedsUpdate && Grade != "P" && (NotOnConsole || !(StateKnown && IsUnlocked));
        private bool _gameRunning;
        public bool GameRunning
        {
            get => _gameRunning;
            set
            {
                _gameRunning = value;
                foreach (var name in new[] { nameof(CanUnlock), nameof(CanPs4Lock), nameof(CanPs5Lock), nameof(CanRemoveDate), nameof(CanSetDate) })
                    PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(name));
            }
        }
        public bool Ps4Live { get; set; }            // states read from the running game
        public bool IsPs4 { get; set; }
        private bool _picked;                        // ticked for Unlock / Lock / date changes
        public bool Picked
        {
            get => _picked;
            set { _picked = value; PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(Picked))); }
        }
        public bool CanPs5Lock => !IsPs4 && !GameRunning && StateKnown && IsUnlocked && Grade != "P";
        public bool CanRemoveDate => !GameRunning && StateKnown && IsUnlocked && UnlockedTime != null;
        public bool CanSetDate => !GameRunning && StateKnown && IsUnlocked;
        public bool CanPs4Lock => Ps4Live && GameRunning && Grade != "P" && (IsUnlocked || NotCounted);

        private Avalonia.Media.IImage? _icon;
        public Avalonia.Media.IImage? Icon
        {
            get => _icon;
            set { _icon = value; PropertyChanged?.Invoke(this, new System.ComponentModel.PropertyChangedEventArgs(nameof(ShownIcon))); }
        }

        public event System.ComponentModel.PropertyChangedEventHandler? PropertyChanged;
    }
}
