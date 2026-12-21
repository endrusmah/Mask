using System;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using System.Security.Principal;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using HIDMaestro;

namespace Mask.HIDMaestroProvisioner
{
    /// <summary>
    /// Cold-path only elevated UMDF2 virtual device provisioner for MaskEngine.
    /// Owns HMContext + HMController lifetime (and \\.\pipe\HIDMaestroOwnerN), prints single-line JSON
    /// metadata to stdout, and blocks on stdin for swap / teardown / EOF while C++23 writes shared memory.
    /// </summary>
    internal static class Program
    {
        private static readonly object s_lifecycleLock = new object();

        private static HMContext? s_context;
        private static HMController? s_mouse;
        private static HMController? s_keyboard;
        private static HMController? s_gamepad;
        private static int s_profileCount;
        private static bool s_tornDown;

        private sealed class ProvisionedControllerMeta
        {
            public string Role { get; init; } = string.Empty;
            public string ProfileId { get; init; } = string.Empty;
            public string ProfileName { get; init; } = string.Empty;
            public int TransportIdx { get; init; } = -1;
            public ushort Vid { get; init; }
            public ushort Pid { get; init; }
            public byte ReportId { get; init; }
            public int ReportLength { get; init; }
            public bool DeliversEveryReport { get; init; }
            public bool ReleasesOnExit { get; init; }
            public string DriverVersion { get; init; } = "2.1.0";
            public string Mode { get; init; } = "kbm-ext";
        }

        private static bool IsProcessElevated()
        {
            using WindowsIdentity identity = WindowsIdentity.GetCurrent();
            WindowsPrincipal principal = new WindowsPrincipal(identity);
            return principal.IsInRole(WindowsBuiltInRole.Administrator);
        }

        private static string JsonEscape(string? value)
        {
            if (string.IsNullOrEmpty(value))
            {
                return string.Empty;
            }
            var sb = new StringBuilder(value.Length + 8);
            foreach (char ch in value)
            {
                switch (ch)
                {
                    case '\\': sb.Append("\\\\"); break;
                    case '"':  sb.Append("\\\""); break;
                    case '\r': sb.Append("\\r"); break;
                    case '\n': sb.Append("\\n"); break;
                    case '\t': sb.Append("\\t"); break;
                    default:
                        if (ch < 0x20)
                        {
                            sb.AppendFormat(CultureInfo.InvariantCulture, "\\u{0:X4}", (int)ch);
                        }
                        else
                        {
                            sb.Append(ch);
                        }
                        break;
                }
            }
            return sb.ToString();
        }

        private static string FormatDeviceJson(ProvisionedControllerMeta? meta)
        {
            if (meta == null)
            {
                return "null";
            }
            return string.Create(CultureInfo.InvariantCulture,
                $"{{\"transportIdx\":{meta.TransportIdx},\"profileId\":\"{JsonEscape(meta.ProfileId)}\",\"profileName\":\"{JsonEscape(meta.ProfileName)}\",\"vid\":{meta.Vid},\"pid\":{meta.Pid},\"reportId\":{meta.ReportId},\"reportLength\":{meta.ReportLength},\"deliversEveryReport\":{(meta.DeliversEveryReport ? "true" : "false")},\"releasesOnExit\":{(meta.ReleasesOnExit ? "true" : "false")},\"mode\":\"{JsonEscape(meta.Mode)}\"}}");
        }

        private static void PrintErrorJson(bool elevated, bool driverInstalled, string error)
        {
            string line = string.Create(CultureInfo.InvariantCulture,
                $"{{\"ok\":false,\"elevated\":{(elevated ? "true" : "false")},\"driverInstalled\":{(driverInstalled ? "true" : "false")},\"profileCount\":{s_profileCount},\"error\":\"{JsonEscape(error)}\"}}");
            Console.Out.WriteLine(line);
            Console.Out.Flush();
        }

        private static void NeutralizeController(HMController? ctrl, string role)
        {
            if (ctrl == null)
            {
                return;
            }
            try
            {
                if (role == "mouse")
                {
                    HMMouseState neutral = default;
                    ctrl.SubmitMouse(in neutral);
                }
                else if (role == "keyboard")
                {
                    ctrl.SubmitKeyboard(HMKeyModifiers.None, ReadOnlySpan<HMKey>.Empty);
                }
                else if (role == "gamepad")
                {
                    HMGamepadState neutralGp = new HMGamepadState();
                    ctrl.SubmitState(in neutralGp);
                }
            }
            catch
            {
                // Best-effort neutral release
            }
        }

        private static string ClassifyGamepadMode(HMProfile profile)
        {
            if (profile.HasExtendedInput && profile.ExtendedReport != null)
            {
                return "extended-64";
            }
            if (string.Equals(profile.DriverMode, "xinputhid", StringComparison.OrdinalIgnoreCase))
            {
                return "xinputhid";
            }
            if (profile.XInput != null)
            {
                return "xusb-companion";
            }
            return "hid-data";
        }

        private static ProvisionedControllerMeta BuildMeta(HMController ctrl, HMProfile profile, string role)
        {
            byte reportId = 0;
            int reportLen = 8;
            string mode = "kbm-ext";

            if (role == "mouse")
            {
                reportId = 0;
                reportLen = profile.InputReportSize > 0 ? profile.InputReportSize : 8;
                mode = "kbm-ext";
            }
            else if (role == "keyboard")
            {
                reportId = 0;
                reportLen = profile.InputReportSize > 0 ? profile.InputReportSize : 8;
                mode = "kbm-ext";
            }
            else if (role == "gamepad")
            {
                mode = ClassifyGamepadMode(profile);
                if (mode == "extended-64" && profile.ExtendedReport != null)
                {
                    reportId = 1;
                    reportLen = 64;
                }
                else if (mode == "xinputhid")
                {
                    reportId = 0;
                    reportLen = profile.InputReportSize > 0 ? profile.InputReportSize : 17;
                }
                else
                {
                    reportId = 0;
                    reportLen = profile.InputReportSize > 0 ? profile.InputReportSize : 18;
                }
            }

            return new ProvisionedControllerMeta
            {
                Role = role,
                ProfileId = profile.Id,
                ProfileName = profile.Name,
                TransportIdx = ctrl.TransportIndex,
                Vid = profile.VendorId,
                Pid = profile.ProductId,
                ReportId = reportId,
                ReportLength = reportLen,
                DeliversEveryReport = ctrl.DeliversEveryReport,
                ReleasesOnExit = ctrl.ReleasesOnConsumerExit,
                DriverVersion = ctrl.DriverVersion?.ToString() ?? "2.1.0",
                Mode = mode
            };
        }

        private static bool ProvisionControllers(
            string requestedMouseId,
            string requestedKbId,
            string? requestedGamepadId,
            [NotNullWhen(true)] out string? jsonLine,
            out string error)
        {
            jsonLine = null;
            error = string.Empty;

            lock (s_lifecycleLock)
            {
                try
                {
                    if (s_context == null)
                    {
                        s_context = new HMContext();
                        s_profileCount = s_context.LoadDefaultProfiles();
                    }

                    bool driverInstalled = s_context.IsDriverInstalled;
                    if (!driverInstalled)
                    {
                        s_context.InstallDriver();
                        driverInstalled = s_context.IsDriverInstalled;
                    }

                    HMProfile? mouseProfile = s_context.GetProfile(requestedMouseId)
                                              ?? s_context.GetProfile("logitech-g502-hero");
                    HMProfile? kbProfile = s_context.GetProfile(requestedKbId)
                                           ?? s_context.GetProfile("keychron-q6");

                    if (mouseProfile == null || kbProfile == null)
                    {
                        error = "Required mouse or keyboard profile not found in HIDMaestro catalog.";
                        return false;
                    }

                    HMProfile? gpProfile = null;
                    if (!string.IsNullOrWhiteSpace(requestedGamepadId) &&
                        !string.Equals(requestedGamepadId, "none", StringComparison.OrdinalIgnoreCase))
                    {
                        gpProfile = s_context.GetProfile(requestedGamepadId)
                                    ?? s_context.GetProfile("xbox-360-wired");
                    }

                    bool isColdStart = (s_mouse == null && s_keyboard == null && s_gamepad == null);
                    if (isColdStart)
                    {
                        HMContext.RemoveAllVirtualControllers(HMCleanupScope.Orphaned, preserveInstall: true);
                    }

                    bool needMouse = (s_mouse == null) ||
                                     !string.Equals(s_mouse.Profile.Id, mouseProfile.Id, StringComparison.OrdinalIgnoreCase);
                    bool needKb = (s_keyboard == null) ||
                                  !string.Equals(s_keyboard.Profile.Id, kbProfile.Id, StringComparison.OrdinalIgnoreCase);
                    bool needGp = (gpProfile == null && s_gamepad != null) ||
                                  (gpProfile != null && (s_gamepad == null ||
                                   !string.Equals(s_gamepad.Profile.Id, gpProfile.Id, StringComparison.OrdinalIgnoreCase)));

                    var toDispose = new List<HMController>(3);
                    if (needMouse && s_mouse != null)
                    {
                        NeutralizeController(s_mouse, "mouse");
                        toDispose.Add(s_mouse);
                        s_mouse = null;
                    }
                    if (needKb && s_keyboard != null)
                    {
                        NeutralizeController(s_keyboard, "keyboard");
                        toDispose.Add(s_keyboard);
                        s_keyboard = null;
                    }
                    if (needGp && s_gamepad != null)
                    {
                        NeutralizeController(s_gamepad, "gamepad");
                        toDispose.Add(s_gamepad);
                        s_gamepad = null;
                    }

                    if (toDispose.Count > 1)
                    {
                        s_context.DisposeControllersInParallel(toDispose, null);
                    }
                    else if (toDispose.Count == 1)
                    {
                        toDispose[0].Dispose();
                    }

                    HMContext ctx = s_context;
                    var tasks = new List<Task>(3);
                    Task<HMController>? mouseTask = null;
                    Task<HMController>? kbTask = null;
                    Task<HMController>? gpTask = null;

                    if (needMouse)
                    {
                        mouseTask = Task.Run(() =>
                        {
                            HMController c = ctx.CreateController(mouseProfile, "mask-hw-mouse-0");
                            NeutralizeController(c, "mouse");
                            return c;
                        });
                        tasks.Add(mouseTask);
                    }
                    if (needKb)
                    {
                        kbTask = Task.Run(() =>
                        {
                            HMController c = ctx.CreateController(kbProfile, "mask-hw-keyboard-0");
                            NeutralizeController(c, "keyboard");
                            return c;
                        });
                        tasks.Add(kbTask);
                    }
                    if (needGp && gpProfile != null)
                    {
                        HMProfile chosenGp = gpProfile;
                        gpTask = Task.Run(() =>
                        {
                            HMController c = ctx.CreateController(chosenGp, "mask-hw-gamepad-0");
                            NeutralizeController(c, "gamepad");
                            return c;
                        });
                        tasks.Add(gpTask);
                    }

                    if (tasks.Count > 0)
                    {
                        try
                        {
                            Task.WaitAll(tasks.ToArray());
                        }
                        catch
                        {
                            if (mouseTask is { IsCompletedSuccessfully: true })
                            {
                                try { mouseTask.Result.Dispose(); } catch { }
                            }
                            if (kbTask is { IsCompletedSuccessfully: true })
                            {
                                try { kbTask.Result.Dispose(); } catch { }
                            }
                            if (gpTask is { IsCompletedSuccessfully: true })
                            {
                                try { gpTask.Result.Dispose(); } catch { }
                            }
                            throw;
                        }
                    }

                    if (mouseTask != null) s_mouse = mouseTask.Result;
                    if (kbTask != null) s_keyboard = kbTask.Result;
                    if (gpTask != null) s_gamepad = gpTask.Result;

                    if (s_mouse == null || s_keyboard == null)
                    {
                        error = "Mouse or keyboard controller creation returned null.";
                        return false;
                    }

                    var mMeta = BuildMeta(s_mouse, s_mouse.Profile, "mouse");
                    var kMeta = BuildMeta(s_keyboard, s_keyboard.Profile, "keyboard");
                    var gMeta = (s_gamepad != null) ? BuildMeta(s_gamepad, s_gamepad.Profile, "gamepad") : null;

                    string drvVer = mMeta.DriverVersion;

                    jsonLine = string.Create(CultureInfo.InvariantCulture,
                        $"{{\"ok\":true,\"elevated\":true,\"driverInstalled\":{(driverInstalled ? "true" : "false")},\"profileCount\":{s_profileCount},\"driverVersion\":\"{JsonEscape(drvVer)}\",\"transportIdx\":{mMeta.TransportIdx},\"vid\":{mMeta.Vid},\"pid\":{mMeta.Pid},\"reportId\":{mMeta.ReportId},\"reportLength\":{mMeta.ReportLength},\"mouse\":{FormatDeviceJson(mMeta)},\"keyboard\":{FormatDeviceJson(kMeta)},\"gamepad\":{FormatDeviceJson(gMeta)}}}");
                    return true;
                }
                catch (Exception ex)
                {
                    Exception actual = (ex is AggregateException agg && agg.InnerException != null)
                        ? agg.InnerException
                        : ex;
                    error = $"{actual.GetType().Name}: {actual.Message}";
                    return false;
                }
            }
        }

        private static void TeardownAll(bool sweepEverything)
        {
            lock (s_lifecycleLock)
            {
                if (s_tornDown)
                {
                    return;
                }
                s_tornDown = true;

                HMController? m = Interlocked.Exchange(ref s_mouse, null);
                HMController? k = Interlocked.Exchange(ref s_keyboard, null);
                HMController? g = Interlocked.Exchange(ref s_gamepad, null);

                NeutralizeController(m, "mouse");
                NeutralizeController(k, "keyboard");
                NeutralizeController(g, "gamepad");

                var list = new List<HMController>(3);
                if (m != null) list.Add(m);
                if (k != null) list.Add(k);
                if (g != null) list.Add(g);

                try
                {
                    if (s_context != null && list.Count > 1)
                    {
                        s_context.DisposeControllersInParallel(list, null);
                    }
                    else
                    {
                        foreach (var c in list)
                        {
                            try { c.Dispose(); } catch { }
                        }
                    }
                }
                catch { }

                try { s_context?.Dispose(); } catch { }
                s_context = null;

                try
                {
                    if (IsProcessElevated())
                    {
                        HMContext.RemoveAllVirtualControllers(
                            sweepEverything ? HMCleanupScope.Everything : HMCleanupScope.Orphaned,
                            preserveInstall: true);
                    }
                }
                catch { }
            }
        }

        private static void ParseCliArgs(string[] args, out string mouseId, out string kbId, out string? gpId)
        {
            mouseId = "logitech-g502-hero";
            kbId = "keychron-q6";
            gpId = null;

            for (int i = 0; i < args.Length; ++i)
            {
                string a = args[i];
                if ((a == "--mouse" || a == "-m") && i + 1 < args.Length)
                {
                    mouseId = args[++i];
                }
                else if ((a == "--keyboard" || a == "-k") && i + 1 < args.Length)
                {
                    kbId = args[++i];
                }
                else if ((a == "--gamepad" || a == "-g") && i + 1 < args.Length)
                {
                    gpId = args[++i];
                }
            }
        }

        private static void ParseSwapCommand(string line, ref string mouseId, ref string kbId, ref string? gpId)
        {
            string trimmed = line.Trim();
            if (trimmed.StartsWith('{'))
            {
                using JsonDocument doc = JsonDocument.Parse(trimmed);
                JsonElement root = doc.RootElement;
                if (root.TryGetProperty("mouse", out var mProp) && mProp.ValueKind == JsonValueKind.String)
                {
                    mouseId = mProp.GetString() ?? mouseId;
                }
                if (root.TryGetProperty("keyboard", out var kProp) && kProp.ValueKind == JsonValueKind.String)
                {
                    kbId = kProp.GetString() ?? kbId;
                }
                if (root.TryGetProperty("gamepad", out var gProp))
                {
                    gpId = (gProp.ValueKind == JsonValueKind.String) ? gProp.GetString() : null;
                }
                return;
            }

            string[] parts = trimmed.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (parts.Length >= 2) mouseId = parts[1];
            if (parts.Length >= 3) kbId = parts[2];
            gpId = (parts.Length >= 4) ? parts[3] : null;
        }

        public static int Main(string[] args)
        {
            Console.OutputEncoding = Encoding.UTF8;
            Console.InputEncoding = Encoding.UTF8;

            ParseCliArgs(args, out string mouseId, out string kbId, out string? gpId);

            if (!IsProcessElevated())
            {
                PrintErrorJson(elevated: false, driverInstalled: false, "Administrator elevation is required to provision HIDMaestro virtual hardware.");
                return 1;
            }

            Console.CancelKeyPress += (_, e) =>
            {
                e.Cancel = true;
                TeardownAll(sweepEverything: false);
            };
            AppDomain.CurrentDomain.ProcessExit += (_, _) =>
            {
                TeardownAll(sweepEverything: false);
            };

            if (!ProvisionControllers(mouseId, kbId, gpId, out string? initJson, out string initError))
            {
                bool drvInstalled = false;
                try { drvInstalled = s_context?.IsDriverInstalled ?? false; } catch { }
                PrintErrorJson(elevated: true, driverInstalled: drvInstalled, initError);
                TeardownAll(sweepEverything: false);
                return 2;
            }

            Console.Out.WriteLine(initJson);
            Console.Out.Flush();

            // Block on stdin until EOF, swap, ping, or teardown command.
            try
            {
                string? line;
                while ((line = Console.In.ReadLine()) != null)
                {
                    string cmd = line.Trim();
                    if (cmd.Length == 0)
                    {
                        continue;
                    }
                    if (string.Equals(cmd, "teardown", StringComparison.OrdinalIgnoreCase) ||
                        string.Equals(cmd, "exit", StringComparison.OrdinalIgnoreCase) ||
                        string.Equals(cmd, "quit", StringComparison.OrdinalIgnoreCase))
                    {
                        TeardownAll(sweepEverything: false);
                        Console.Out.WriteLine("{\"ok\":true,\"event\":\"teardown\"}");
                        Console.Out.Flush();
                        return 0;
                    }
                    if (string.Equals(cmd, "teardown-all", StringComparison.OrdinalIgnoreCase))
                    {
                        TeardownAll(sweepEverything: true);
                        Console.Out.WriteLine("{\"ok\":true,\"event\":\"teardown-all\"}");
                        Console.Out.Flush();
                        return 0;
                    }
                    if (string.Equals(cmd, "ping", StringComparison.OrdinalIgnoreCase))
                    {
                        Console.Out.WriteLine("{\"ok\":true,\"event\":\"pong\"}");
                        Console.Out.Flush();
                        continue;
                    }
                    if (cmd.StartsWith("swap", StringComparison.OrdinalIgnoreCase) || cmd.StartsWith('{'))
                    {
                        ParseSwapCommand(cmd, ref mouseId, ref kbId, ref gpId);
                        if (ProvisionControllers(mouseId, kbId, gpId, out string? swapJson, out string swapErr))
                        {
                            Console.Out.WriteLine(swapJson);
                        }
                        else
                        {
                            PrintErrorJson(elevated: true, driverInstalled: s_context?.IsDriverInstalled ?? false, swapErr);
                        }
                        Console.Out.Flush();
                    }
                }
            }
            catch
            {
                // stdin closed or broken pipe -> fail-safe teardown
            }

            TeardownAll(sweepEverything: false);
            return 0;
        }
    }
}
