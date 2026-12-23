using Nekotia;

namespace Nekotia.OS;

internal unsafe struct BootArguments
{
    public bool Test;
    public byte* InitName;
    public int InitLength;

    public static BootArguments Parse(byte* commandLine)
    {
        BootArguments arguments = default;
        if (commandLine == null)
        {
            return arguments;
        }

        byte* cursor = commandLine;
        while (*cursor != 0)
        {
            if (IsSeparator(*cursor))
            {
                cursor++;
                continue;
            }

            byte* start = cursor;
            while (*cursor != 0 && !IsSeparator(*cursor))
            {
                cursor++;
            }

            int length = (int)(cursor - start);
            if (length == 4 && Str.StartsWith(start, "test"))
            {
                arguments.Test = true;
            }
            else if (arguments.InitName == null && length >= 5 && Str.StartsWith(start, "init="))
            {
                arguments.InitName = start + 5;
                arguments.InitLength = length - 5;
            }
        }

        return arguments;
    }

    static bool IsSeparator(byte value) => value == ' ' || value == '\t';
}
