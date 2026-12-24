namespace Nekotia.Hal;

/// <summary>Signed modules from /lib/drivers. Only the kernel manages their lifetime.</summary>
public static unsafe class DriverManager
{
    [Native("::neko::drivers::list")]
    public static extern void List();

    [Native("::neko::drivers::dispatch")]
    public static extern long Dispatch(byte* action, byte* name, ulong request, ulong argument);

    [Native("::neko::drivers::selftest")]
    public static extern bool SelfTest();
}
