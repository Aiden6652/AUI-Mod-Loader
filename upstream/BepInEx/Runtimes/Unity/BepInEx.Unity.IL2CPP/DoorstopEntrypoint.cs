using System;
using System.Diagnostics;
using System.IO;
using System.Threading;
using BepInEx;
using BepInEx.IOS;
using BepInEx.Preloader.Core;
using BepInEx.Unity.IL2CPP;
using BepInEx.Unity.IL2CPP.Utils;
using MonoMod.Utils;

// ReSharper disable once CheckNamespace
namespace Doorstop;

internal static class Entrypoint
{
    /// <summary>
    ///     The main entrypoint of BepInEx, called from Doorstop.
    /// </summary>
    public static void Start()
    {
        // We set it to the current directory first as a fallback, but try to use the same location as the .exe file.
        var silentExceptionLog = Environment.GetEnvironmentVariable("BEPINEX_PRELOADER_LOG") ??
                                 $"preloader_{DateTime.Now:yyyyMMdd_HHmmss_fff}.log";
        var isIOS = IOSPlatform.IsIOS;
        Mutex mutex = null;

        try
        {
            EnvVars.LoadVars();

            var logDir = Path.GetDirectoryName(EnvVars.DOORSTOP_PROCESS_PATH);
            if (isIOS)
            {
                // iOS app bundle is read-only; preloader exceptions go to Documents/BepInEx.
                logDir = IOSPlatform.BepInExRootPath;
                Directory.CreateDirectory(logDir);
            }

            silentExceptionLog =
                !string.IsNullOrEmpty(logDir) ? Path.Combine(logDir, silentExceptionLog) : silentExceptionLog;

            if (!isIOS)
            {
                var mutexId = Utility.HashStrings(Process.GetCurrentProcess().ProcessName, EnvVars.DOORSTOP_PROCESS_PATH,
                                                  typeof(Entrypoint).FullName);

                mutex = new Mutex(false, $"Global\\{mutexId}");
                mutex.WaitOne();
            }

            UnityPreloaderRunner.PreloaderMain();
        }
        catch (Exception ex)
        {
            File.WriteAllText(silentExceptionLog, ex.ToString());

            try
            {
                if (!isIOS && PlatformHelper.Is(Platform.Windows))
                {
                    MessageBox.Show("Failed to start BepInEx", "BepInEx");
                }
                else if (!isIOS && NotifySend.IsSupported)
                {
                    NotifySend.Send("Failed to start BepInEx", "Check logs for details");
                }
                else if (isIOS || string.IsNullOrEmpty(Environment.GetEnvironmentVariable("BEPINEX_FAIL_FAST")))
                {
                    // Don't exit the game if we have no way of signaling to the user that a crash happened
                    return;
                }
            }
            catch (Exception)
            {
                // ignored
            }

            Environment.Exit(1);
        }
        finally
        {
            mutex?.ReleaseMutex();
        }
    }
}
