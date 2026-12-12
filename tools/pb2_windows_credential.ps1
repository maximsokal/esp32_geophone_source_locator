function Get-Pb2PasswordLine {
    param([string]$User = 'debian')
    if (-not ("Pb2MonitorCredential" -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

public static class Pb2MonitorCredential
{
    [StructLayout(LayoutKind.Sequential)]
    private struct Credential
    {
        public uint Flags, Type;
        public IntPtr Target, Comment;
        public System.Runtime.InteropServices.ComTypes.FILETIME LastWritten;
        public uint SecretSize;
        public IntPtr Secret;
        public uint Persist, AttributeCount;
        public IntPtr Attributes, Alias, User;
    }

    [DllImport("advapi32.dll", EntryPoint = "CredReadW", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool CredRead(string target, uint type, uint flags, out IntPtr credential);

    [DllImport("advapi32.dll")]
    private static extern void CredFree(IntPtr credential);

    public static byte[] Read(string user)
    {
        IntPtr pointer;
        if (!CredRead("PocketBeagle2-sudo", 1, 0, out pointer))
        {
            int error = Marshal.GetLastWin32Error();
            if (error == 1168)
                throw new InvalidOperationException("Add the Generic Windows credential PocketBeagle2-sudo for debian.");
            throw new Win32Exception(error, "Could not read PocketBeagle2-sudo from Windows Credential Manager.");
        }

        try
        {
            var entry = (Credential)Marshal.PtrToStructure(pointer, typeof(Credential));
            if (Marshal.PtrToStringUni(entry.User) != user ||
                entry.Secret == IntPtr.Zero || entry.SecretSize == 0 || entry.SecretSize % 2 != 0)
                throw new InvalidOperationException("PocketBeagle2-sudo must match the configured SSH user and contain a password.");

            var chars = new char[entry.SecretSize / 2];
            try
            {
                Marshal.Copy(entry.Secret, chars, 0, chars.Length);
                int length = chars.Length;
                while (length > 0 && chars[length - 1] == '\0')
                    length--;
                if (length == 0)
                    throw new InvalidOperationException("PocketBeagle2-sudo contains an empty password.");
                for (int index = 0; index < length; index++)
                {
                    if (char.IsControl(chars[index]))
                        throw new InvalidOperationException("The PocketBeagle password contains a serial control character.");
                }
                var passwordLine = new byte[Encoding.UTF8.GetByteCount(chars, 0, length) + 1];
                Encoding.UTF8.GetBytes(chars, 0, length, passwordLine, 0);
                passwordLine[passwordLine.Length - 1] = 13;
                return passwordLine;
            }
            finally
            {
                Array.Clear(chars, 0, chars.Length);
                Marshal.Copy(new byte[entry.SecretSize], 0, entry.Secret, (int)entry.SecretSize);
            }
        }
        finally
        {
            CredFree(pointer);
        }
    }
}
'@
    }
    return ,([Pb2MonitorCredential]::Read($User))
}
