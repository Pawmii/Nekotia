using Nekotia;
using Nekotia.Hal;
using Nekotia.IO;
using Nekotia.Processes;

namespace Nekotia.OS;

internal static unsafe class BootVolume
{
    const string Device = "vda";
    const string MountPoint = "/mnt";

    [BootStep(BootPhase.Storage, 10)]
    public static void Mount()
    {
        int deviceIndex = Block.Find(Device);
        if (deviceIndex < 0)
        {
            return;
        }

        byte* deviceName = Str.Bytes(Device);
        bool needsFormat = !Fat.Probe(deviceName);
        if (needsFormat && !FormatNewVolume((uint)deviceIndex, deviceName))
        {
            return;
        }

        long result = Fat.Mount(deviceName, Str.Bytes(MountPoint));
        if (result < 0)
        {
            Log.Error($"disk: cannot mount /dev/{Device}: {Process.ErrorText(result)}");
            return;
        }

        if (needsFormat)
        {
            WriteWelcomeFile();
        }

        ReportMount(deviceName);
    }

    static bool FormatNewVolume(uint deviceIndex, byte* deviceName)
    {
        if (!HasEmptyFirstSector(deviceIndex))
        {
            Log.Info("disk: /dev/vda has no FAT32 file system — `mkfs vda` (erases it), then `mount vda /mnt`");
            return false;
        }

        long result = Fat.Format(deviceName, Str.Bytes("NEKOTIA"));
        if (result < 0)
        {
            Log.Error($"disk: cannot format /dev/{Device}: {Process.ErrorText(result)}");
            return false;
        }

        Log.Info("disk: /dev/vda was empty — formatted as FAT32");
        return true;
    }

    static bool HasEmptyFirstSector(uint deviceIndex)
    {
        const int BytesToCheck = 512;
        byte* sector = stackalloc byte[BytesToCheck];
        if (Block.ReadBytes(deviceIndex, 0, sector, BytesToCheck) != BytesToCheck)
        {
            return false;
        }

        for (int i = 0; i < BytesToCheck; i++)
        {
            if (sector[i] != 0)
            {
                return false;
            }
        }

        return true;
    }

    static void WriteWelcomeFile()
    {
        const string Text = "This file lives on build/disk.img (FAT32). Everything you put in /mnt survives a reboot.\n";
        ulong length = Str.Length(Text);
        long written = Vfs.WriteAll("/mnt/readme.txt", Str.Bytes(Text), length);
        if (written != (long)length)
        {
            Log.Warn("disk: could not write /mnt/readme.txt");
        }

        long result = Vfs.Sync();
        if (result < 0)
        {
            Log.Warn($"disk: could not sync /mnt: {Process.ErrorText(result)}");
        }
    }

    static void ReportMount(byte* deviceName)
    {
        MountInfo mount = default;
        for (uint index = 0; Vfs.GetMount(index, out mount); index++)
        {
            if (Str.Equals(mount.Path, MountPoint))
            {
                Log.Info($"disk: /dev/{deviceName} (FAT32) mounted on {MountPoint}, {mount.FreeBytes:size} free of {mount.TotalBytes:size}");
                return;
            }
        }

        Log.Info($"disk: /dev/{deviceName} (FAT32) mounted on {MountPoint}");
    }
}
