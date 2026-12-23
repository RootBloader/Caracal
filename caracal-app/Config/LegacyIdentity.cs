using System.IO;
using System.Security.Cryptography;
using Caracal.App.Interop;

namespace Caracal.App.Config;

/// <summary>
/// Removes the client certificate the app used to keep for itself.
///
/// Until this release the app configured the host by pairing with it as if it
/// were a remote Moonlight client, so it generated an RSA-2048 key, stored it
/// unprotected in %LOCALAPPDATA%\Caracal\client.pfx, and persisted a copy into
/// the Windows key store. That key is a credential which would still open a
/// full GameStream session on this machine, and nothing will ever present it
/// again. It goes.
///
/// The host clears its own half separately, at startup: the pairing rows those
/// certificates created are dropped by nvhttp::remove_legacy_self_pairings.
///
/// Everything here is best effort and a no-op on a fresh install.
/// </summary>
internal static class LegacyIdentity
{
    /// <summary>
    /// Deletes the stored key material, if any is left.
    ///
    /// Order matters. keyname.txt is the only record of which key container in
    /// the Windows store belongs to us, so the container is deleted first;
    /// removing the name file first would orphan a key nobody can identify,
    /// which is exactly what happened to builds before that file existed.
    /// </summary>
    public static void Remove()
    {
        try
        {
            var localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
            if (string.IsNullOrEmpty(localAppData))
            {
                return;
            }
            var dir = Path.Combine(localAppData, "Caracal");
            if (!Directory.Exists(dir))
            {
                return;
            }

            DeleteRecordedKey(Path.Combine(dir, "keyname.txt"));

            bool removedAnything = false;
            foreach (var name in new[] { "client.pfx", "keyname.txt", "uniqueid.txt", "servercert.pem" })
            {
                var path = Path.Combine(dir, name);
                if (!File.Exists(path))
                {
                    continue;
                }
                File.Delete(path);
                removedAnything = true;
            }

            if (removedAnything)
            {
                HostBridge.Log(2, "Removed the certificate the Caracal app used to pair with this host. "
                                  + "It configures the host directly now and no longer needs one.");
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or ArgumentException)
        {
            HostBridge.Log(3, "Could not remove the old Caracal app certificate: " + e.Message);
        }
    }

    /// <summary>Deletes the key container named in keyname.txt, if it opens.</summary>
    private static void DeleteRecordedKey(string keyNamePath)
    {
        try
        {
            if (!File.Exists(keyNamePath))
            {
                return;
            }
            var name = File.ReadAllText(keyNamePath).Trim();
            if (name.Length > 0)
            {
                CngKey.Open(name).Delete();  // Delete also closes the handle
            }
        }
        catch (Exception e) when (e is CryptographicException or IOException or UnauthorizedAccessException or PlatformNotSupportedException)
        {
            // Already gone, or not a CNG key, or not ours to delete. The file
            // still goes, because it names nothing useful either way.
        }
    }
}
