// SPDX-License-Identifier: GPL-2.0-only
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Xml;

namespace NekoDrop.Probe
{
    // Profile backup keeps the protected Native Wi-Fi XML in memory.
    public sealed class WlanProfiles : IDisposable
    {
        private const uint GroupPolicy = 1;
        private const uint PerUser = 2;
        private const uint CurrentConnection = 7;
        private const uint ChannelNumber = 8;
        private const int InvalidState = 5023;
        private const int AlreadyExists = 183;
        private IntPtr handle;

        private sealed class Profile
        {
            public string Name;
            public string Xml;
            public uint Flags;
            public bool HasProtectedKey;
            public bool Enterprise;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct ProfileInfo
        {
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Name;
            public uint Flags;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct ConnectParameters
        {
            public uint Mode;
            [MarshalAs(UnmanagedType.LPWStr)] public string Profile;
            public IntPtr Ssid;
            public IntPtr BssidList;
            public uint BssType;
            public uint Flags;
        }

        private readonly List<Profile> backup = new List<Profile>();
        private string connectedProfile;
        private string peapConfiguration;
        public int SavedCount { get { return backup.Count; } }
        public bool HadConnection { get { return !String.IsNullOrEmpty(connectedProfile); } }
        public bool HasEnterpriseProfiles { get; private set; }
        public bool ConnectedEnterpriseProfile { get; private set; }
        public bool HasSavedPeapCredential { get; private set; }
        public bool AppliedSavedPeapCredential { get; private set; }

        public WlanProfiles()
        {
            OpenSession();
        }

        private void OpenSession()
        {
            if (handle != IntPtr.Zero) WlanCloseHandle(handle, IntPtr.Zero);
            handle = IntPtr.Zero;
            uint version;
            Check(WlanOpenHandle(2, IntPtr.Zero, out version, out handle), "open WLAN service");
        }

        public void Capture(Guid adapter)
        {
            connectedProfile = ConnectedProfile(adapter);
            backup.Clear();
            HasEnterpriseProfiles = false;
            ConnectedEnterpriseProfile = false;
            peapConfiguration = null;
            HasSavedPeapCredential = AppliedSavedPeapCredential = false;
            foreach (ProfileInfo info in List(adapter))
            {
                Profile profile = Read(adapter, info.Name);
                HasEnterpriseProfiles |= profile.Enterprise;
                if (profile.Name == connectedProfile) ConnectedEnterpriseProfile = profile.Enterprise;
                if ((info.Flags & GroupPolicy) == 0)
                {
                    backup.Add(profile);
                    if (profile.Name == connectedProfile) peapConfiguration = GetPeapConfiguration(profile);
                }
            }
            HasSavedPeapCredential = peapConfiguration != null && WithStoredCredential(null);
        }

        // Used only for an explicitly requested Personal Wi-Fi test. The caller
        // creates an Administrators/SYSTEM-only workspace and owns its cleanup.
        public void WritePersonalStationConfig(Guid adapter, string destination, string bssid, int channel)
        {
            if (!HadConnection || !IsReconnected(adapter) || ConnectedEnterpriseProfile ||
                (channel != 6 && channel != 9 && channel != 44))
                throw new InvalidOperationException("The connected WLAN is unsuitable for this station test.");
            uint size, type;
            IntPtr current;
            Check(WlanQueryInterface(handle, ref adapter, ChannelNumber, IntPtr.Zero, out size, out current, out type),
                "read the current WLAN channel");
            try
            {
                if (size < 4 || Marshal.ReadInt32(current) != channel)
                    throw new InvalidOperationException("The hotspot is no longer on the requested test channel.");
            }
            finally { WlanFreeMemory(current); }
            Check(WlanQueryInterface(handle, ref adapter, CurrentConnection, IntPtr.Zero, out size, out current, out type),
                "read the selected hotspot addresses");
            string ssid;
            try
            {
                // The connection's association record begins after two enums and
                // the 256-wide-character profile name. It starts with DOT11_SSID,
                // then the BSS type and six address bytes.
                const int Association = 520, Bssid = Association + 36 + 4;
                if (size < 604 || Marshal.ReadInt32(current) != 1 ||
                    Marshal.ReadInt32(current, 596) != 7 || Marshal.ReadInt32(current, 600) != 4)
                    throw new InvalidOperationException("The hotspot is no longer connected with WPA2-Personal CCMP.");
                int ssidLength = Marshal.ReadInt32(current, Association);
                if (ssidLength < 1 || ssidLength > 32)
                    throw new InvalidOperationException("Invalid hotspot SSID length.");
                var rawSsid = new byte[ssidLength];
                var rawBssid = new byte[6];
                Marshal.Copy(IntPtr.Add(current, Association + 4), rawSsid, 0, ssidLength);
                Marshal.Copy(IntPtr.Add(current, Bssid), rawBssid, 0, rawBssid.Length);
                if (!String.Equals(BitConverter.ToString(rawBssid).Replace('-', ':'), bssid, StringComparison.OrdinalIgnoreCase))
                    throw new InvalidOperationException("The hotspot BSSID changed before the test.");
                ssid = new UTF8Encoding(false, true).GetString(rawSsid);
                if (ssid.IndexOfAny(new[] {'\r', '\n', '\0'}) >= 0)
                    throw new InvalidOperationException("The hotspot SSID cannot be represented in sta.conf.");
            }
            finally { WlanFreeMemory(current); }
            const uint GetPlaintextKey = 4;
            uint flags = GetPlaintextKey, access;
            IntPtr data;
            Check(WlanGetProfile(handle, ref adapter, connectedProfile, IntPtr.Zero, out data, ref flags, out access),
                "read the connected Personal WLAN key");
            try
            {
                var document = new XmlDocument { XmlResolver = null };
                document.LoadXml(Marshal.PtrToStringUni(data));
                var key = document.SelectSingleNode("//*[local-name()='sharedKey']/*[local-name()='keyMaterial']");
                var protection = document.SelectSingleNode("//*[local-name()='sharedKey']/*[local-name()='protected']");
                string psk = key != null && protection != null && protection.InnerText == "false"
                    ? key.InnerText : PromptForHotspotPassword();
                if (psk.Length < 8 || psk.Length > 64)
                    throw new InvalidOperationException("The hotspot password must be 8–63 characters or a 64-digit PSK.");
                if (psk.Length != 64)
                {
                    using (var derive = new Rfc2898DeriveBytes(psk, Encoding.UTF8.GetBytes(ssid), 4096))
                    {
                        byte[] pmk = derive.GetBytes(32);
                        try { psk = BitConverter.ToString(pmk).Replace("-", ""); }
                        finally { Array.Clear(pmk, 0, pmk.Length); }
                    }
                }
                File.WriteAllText(destination, "ssid=" + ssid + "\nbssid=" + bssid + "\nchannel=" + channel +
                    "\npsk=" + psk + "\ntap=nekodrop\n", new UTF8Encoding(false));
            }
            finally { WlanFreeMemory(data); }
        }

        private static string PromptForHotspotPassword()
        {
            var prompt = new CredentialPrompt {
                Size = Marshal.SizeOf(typeof(CredentialPrompt)),
                Caption = "NekoDrop - hotspot test",
                Message = "Enter the test hotspot's Wi-Fi password. This is used once for the test."
            };
            var user = new StringBuilder("hotspot", 513);
            const int capacity = 257;
            IntPtr password = Marshal.AllocHGlobal(capacity * sizeof(char));
            bool save = false;
            try
            {
                ClearCharacters(password, capacity);
                const uint generic = 0x40000, alwaysShow = 0x80, excludeCertificates = 8, doNotPersist = 2;
                Check(CredUIPromptForCredentials(ref prompt, "NekoDrop RTL8851BE hotspot test",
                    IntPtr.Zero, 0, user, user.Capacity, password, capacity, ref save,
                    generic | alwaysShow | excludeCertificates | doNotPersist), "read the test hotspot password");
                return Marshal.PtrToStringUni(password) ?? "";
            }
            finally { ClearCharacters(password, capacity); Marshal.FreeHGlobal(password); }
        }

        public bool Reconnect(Guid adapter)
        {
            // PnP reinstalls may invalidate the old WLAN service session.
            // Keep the protected profile snapshot and open a new handle.
            OpenSession();
            var live = new Dictionary<string, uint>(StringComparer.Ordinal);
            foreach (ProfileInfo item in List(adapter)) live[item.Name] = item.Flags;
            // Newly added profiles go to the head of the list. Restore in reverse
            // order to keep their relative priority on a re-enumerated adapter.
            for (int i = backup.Count - 1; i >= 0; --i)
            {
                Profile profile = backup[i];
                uint flags;
                bool exists = live.TryGetValue(profile.Name, out flags);
                bool replaceMissingKey = exists && flags == profile.Flags && profile.HasProtectedKey &&
                    !Read(adapter, profile.Name).HasProtectedKey;
                if (exists && !replaceMissingKey) continue;
                uint reason;
                int result = WlanSetProfile(handle, ref adapter, profile.Flags, profile.Xml, null,
                    replaceMissingKey, IntPtr.Zero, out reason);
                if (result != AlreadyExists) Check(result, "restore a WLAN profile (reason " + reason + ")");
            }
            if (!HadConnection || IsReconnected(adapter)) return false;
            if (HasSavedPeapCredential)
            {
                if (!String.Equals(peapConfiguration, GetPeapConfiguration(Read(adapter, connectedProfile)),
                                   StringComparison.Ordinal))
                    throw new InvalidOperationException("The restored PEAP configuration differs from the original.");
                if (!AppliedSavedPeapCredential)
                    AppliedSavedPeapCredential = WithStoredCredential(c => ApplyPeapCredential(adapter, c));
            }
            var request = new ConnectParameters { Profile = connectedProfile, BssType = 3 };
            Check(WlanConnect(handle, ref adapter, ref request, IntPtr.Zero), "reconnect saved WLAN profile");
            return true;
        }

        private static string GetPeapConfiguration(Profile profile)
        {
            if (!profile.Enterprise) return null;
            var document = new XmlDocument { XmlResolver = null };
            document.LoadXml(profile.Xml);
            XmlNode config = document.SelectSingleNode("//*[local-name()='OneX']//*[local-name()='EapHostConfig']");
            if (config == null) return null;
            XmlNode type = config.SelectSingleNode("./*[local-name()='EapMethod']/*[local-name()='Type']");
            XmlNode inner = config.SelectSingleNode(".//*[local-name()='Eap']/*[local-name()='EapType']/*[local-name()='Eap']/*[local-name()='Type']");
            if (type == null || type.InnerText != "25" || inner == null || inner.InnerText != "26")
                return null;
            return config.OuterXml;
        }

        private string CredentialTarget { get { return "NekoDrop/RTL8851BE/WLAN/" + connectedProfile; } }

        public bool PromptToSavePeapCredential()
        {
            if (peapConfiguration == null)
                throw new InvalidOperationException("Connect to a non-policy PEAP/MS-CHAPv2 profile first.");
            var prompt = new CredentialPrompt {
                Size = Marshal.SizeOf(typeof(CredentialPrompt)),
                Caption = "NekoDrop - Wi-Fi recovery",
                Message = "Enter the Wi-Fi sign-in for " + connectedProfile +
                    ". This PC will save it for NekoDrop in Windows Credential Manager."
            };
            var user = new StringBuilder(513);
            const int passwordCapacity = 257;
            IntPtr password = Marshal.AllocHGlobal(passwordCapacity * sizeof(char));
            bool save = false;
            try
            {
                ClearCharacters(password, passwordCapacity);
                const uint generic = 0x40000, alwaysShow = 0x80, excludeCertificates = 8, doNotPersist = 2;
                int status = CredUIPromptForCredentials(ref prompt, CredentialTarget, IntPtr.Zero, 0,
                    user, user.Capacity, password, passwordCapacity, ref save,
                    generic | alwaysShow | excludeCertificates | doNotPersist);
                if (status == 1223) return false;
                Check(status, "open the Wi-Fi credential prompt");
                int length = 0;
                while (length < passwordCapacity && Marshal.ReadInt16(password, length * 2) != 0) ++length;
                if (user.Length == 0 || length == 0 || length == passwordCapacity)
                    throw new InvalidOperationException("Both the Wi-Fi username and password are required.");
                var credential = new Credential {
                    Type = 1, Persist = 2, TargetName = CredentialTarget, UserName = user.ToString(),
                    BlobSize = length * sizeof(char), Blob = password
                };
                if (!CredWrite(ref credential, 0)) Check(Marshal.GetLastWin32Error(), "save the Wi-Fi credential");
                return true;
            }
            finally { ClearCharacters(password, passwordCapacity); Marshal.FreeHGlobal(password); }
        }

        private static void ClearCharacters(IntPtr buffer, int characters)
        {
            for (int i = 0; i < characters; ++i) Marshal.WriteInt16(buffer, i * sizeof(char), 0);
        }

        private bool WithStoredCredential(Action<Credential> use)
        {
            IntPtr data;
            if (!CredRead(CredentialTarget, 1, 0, out data))
            {
                int status = Marshal.GetLastWin32Error();
                if (status == 1168) return false;
                Check(status, "read the Wi-Fi recovery credential");
            }
            try
            {
                var credential = (Credential)Marshal.PtrToStructure(data, typeof(Credential));
                if (String.IsNullOrEmpty(credential.UserName) || credential.BlobSize <= 0 ||
                    credential.BlobSize % sizeof(char) != 0 || credential.Blob == IntPtr.Zero)
                    return false;
                if (use != null) use(credential);
                return true;
            }
            finally { CredFree(data); }
        }

        private void ApplyPeapCredential(Guid adapter, Credential credential)
        {
            const string root = "http://www.microsoft.com/provisioning/";
            string user = credential.UserName;
            string domain = "";
            int separator = user.IndexOf('\\');
            if (separator != -1)
            {
                domain = user.Substring(0, separator);
                user = user.Substring(separator + 1);
            }
            string host = root + "EapHostUserCredentials";
            string common = root + "EapCommon";
            string eap = root + "BaseEapUserPropertiesV1";
            string peap = root + "MsPeapUserPropertiesV1";
            string chap = root + "MsChapV2UserPropertiesV1";
            var xml = new StringBuilder();
            var password = new char[credential.BlobSize / sizeof(char)];
            try
            {
                Marshal.Copy(credential.Blob, password, 0, password.Length);
                using (var writer = XmlWriter.Create(xml, new XmlWriterSettings { OmitXmlDeclaration = true }))
                {
                    writer.WriteStartElement("EapHostUserCredentials", host);
                    writer.WriteStartElement("EapMethod", host);
                    writer.WriteElementString("Type", common, "25");
                    writer.WriteElementString("AuthorId", common, "0");
                    writer.WriteEndElement();
                    writer.WriteStartElement("Credentials", host);
                    writer.WriteStartElement("Eap", eap);
                    writer.WriteElementString("Type", eap, "25");
                    writer.WriteStartElement("EapType", peap);
                    writer.WriteStartElement("Eap", eap);
                    writer.WriteElementString("Type", eap, "26");
                    writer.WriteStartElement("EapType", chap);
                    writer.WriteElementString("Username", chap, user);
                    writer.WriteStartElement("Password", chap);
                    writer.WriteChars(password, 0, password.Length);
                    writer.WriteEndElement();
                    if (domain.Length != 0) writer.WriteElementString("LogonDomain", chap, domain);
                    writer.WriteEndDocument();
                }
                var chars = new char[xml.Length + 1];
                IntPtr data = Marshal.AllocHGlobal(chars.Length * sizeof(char));
                try
                {
                    xml.CopyTo(0, chars, 0, xml.Length);
                    Marshal.Copy(chars, 0, data, chars.Length);
                    Check(WlanSetProfileEapXmlUserData(handle, ref adapter, connectedProfile, 0, data, IntPtr.Zero),
                          "set the current user's PEAP credentials");
                }
                finally { Array.Clear(chars, 0, chars.Length); ClearCharacters(data, chars.Length); Marshal.FreeHGlobal(data); }
            }
            finally
            {
                Array.Clear(password, 0, password.Length);
                for (int i = 0; i < xml.Length; ++i) xml[i] = '\0';
            }
        }

        public bool IsReconnected(Guid adapter)
        {
            return HadConnection && String.Equals(connectedProfile, ConnectedProfile(adapter), StringComparison.Ordinal);
        }

        private string ConnectedProfile(Guid adapter)
        {
            IntPtr data;
            uint size, type;
            int status = WlanQueryInterface(handle, ref adapter, CurrentConnection, IntPtr.Zero, out size, out data, out type);
            if (status == InvalidState) return null;
            Check(status, "query current WLAN connection");
            try
            {
                // WLAN_CONNECTION_ATTRIBUTES starts with state and mode, then
                // the 256-character Unicode profile name.
                if (size < 520 || Marshal.ReadInt32(data) != 1) return null;
                return Marshal.PtrToStringUni(IntPtr.Add(data, 8), 256).TrimEnd('\0');
            }
            finally { WlanFreeMemory(data); }
        }

        private List<ProfileInfo> List(Guid adapter)
        {
            IntPtr data;
            Check(WlanGetProfileList(handle, ref adapter, IntPtr.Zero, out data), "list saved WLAN profiles");
            try
            {
                int count = Marshal.ReadInt32(data);
                int size = Marshal.SizeOf(typeof(ProfileInfo));
                var result = new List<ProfileInfo>(count);
                for (int i = 0; i < count; ++i)
                    result.Add((ProfileInfo)Marshal.PtrToStructure(IntPtr.Add(data, 8 + i * size), typeof(ProfileInfo)));
                return result;
            }
            finally { WlanFreeMemory(data); }
        }

        private Profile Read(Guid adapter, string name)
        {
            uint flags = 0, access;
            IntPtr data;
            Check(WlanGetProfile(handle, ref adapter, name, IntPtr.Zero, out data, ref flags, out access), "read saved WLAN profile");
            try
            {
                string xml = Marshal.PtrToStringUni(data);
                var document = new XmlDocument { XmlResolver = null };
                document.LoadXml(xml);
                XmlNode key = document.SelectSingleNode("//*[local-name()='sharedKey']/*[local-name()='keyMaterial']");
                XmlNode protection = document.SelectSingleNode("//*[local-name()='sharedKey']/*[local-name()='protected']");
                XmlNode oneX = document.SelectSingleNode("//*[local-name()='OneX']");
                XmlNode useOneX = document.SelectSingleNode("//*[local-name()='useOneX']");
                bool enterprise = oneX != null || (useOneX != null && useOneX.InnerText == "true");
                bool hasKey = key != null && !String.IsNullOrWhiteSpace(key.InnerText);
                if (hasKey && (protection == null || protection.InnerText != "true"))
                    throw new InvalidOperationException("WLAN service did not return a protected key");
                return new Profile { Name = name, Xml = xml, Flags = flags & PerUser,
                    HasProtectedKey = hasKey, Enterprise = enterprise };
            }
            finally { WlanFreeMemory(data); }
        }

        public void Dispose()
        {
            backup.Clear();
            connectedProfile = null;
            if (handle == IntPtr.Zero) return;
            WlanCloseHandle(handle, IntPtr.Zero);
            handle = IntPtr.Zero;
        }

        private static void Check(int status, string operation)
        {
            if (status != 0) throw new Win32Exception(status, operation + " (Win32 " + status + ")");
        }

        [DllImport("wlanapi.dll")] private static extern int WlanOpenHandle(uint requestedVersion, IntPtr reserved, out uint version, out IntPtr handle);
        [DllImport("wlanapi.dll")] private static extern int WlanCloseHandle(IntPtr handle, IntPtr reserved);
        [DllImport("wlanapi.dll")] private static extern void WlanFreeMemory(IntPtr memory);
        [DllImport("wlanapi.dll")] private static extern int WlanGetProfileList(IntPtr handle, ref Guid adapter, IntPtr reserved, out IntPtr list);
        [DllImport("wlanapi.dll", CharSet = CharSet.Unicode)] private static extern int WlanGetProfile(IntPtr handle, ref Guid adapter, string name, IntPtr reserved, out IntPtr xml, ref uint flags, out uint grantedAccess);
        [DllImport("wlanapi.dll", CharSet = CharSet.Unicode)] private static extern int WlanSetProfile(IntPtr handle, ref Guid adapter, uint flags, string xml, string security, bool overwrite, IntPtr reserved, out uint reason);
        [DllImport("wlanapi.dll")] private static extern int WlanQueryInterface(IntPtr handle, ref Guid adapter, uint opcode, IntPtr reserved, out uint size, out IntPtr data, out uint valueType);
        [DllImport("wlanapi.dll")] private static extern int WlanConnect(IntPtr handle, ref Guid adapter, ref ConnectParameters request, IntPtr reserved);
        [DllImport("wlanapi.dll", CharSet = CharSet.Unicode)] private static extern int WlanSetProfileEapXmlUserData(IntPtr handle, ref Guid adapter, string profile, uint flags, IntPtr xml, IntPtr reserved);

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct CredentialPrompt
        {
            public int Size;
            public IntPtr Parent;
            public string Message, Caption;
            public IntPtr Banner;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct Credential
        {
            public uint Flags, Type;
            public string TargetName, Comment;
            public System.Runtime.InteropServices.ComTypes.FILETIME LastWritten;
            public int BlobSize;
            public IntPtr Blob;
            public uint Persist, AttributeCount;
            public IntPtr Attributes;
            public string TargetAlias, UserName;
        }

        [DllImport("credui.dll", CharSet = CharSet.Unicode)] private static extern int CredUIPromptForCredentials(ref CredentialPrompt prompt, string target, IntPtr context, int error, StringBuilder user, int userCapacity, IntPtr password, int passwordCapacity, ref bool save, uint flags);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)] private static extern bool CredRead(string target, uint type, uint flags, out IntPtr credential);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)] private static extern bool CredWrite(ref Credential credential, uint flags);
        [DllImport("advapi32.dll")] private static extern void CredFree(IntPtr credential);
    }
}
