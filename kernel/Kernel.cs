using Nekotia;
using Nekotia.Hal;

namespace Nekotia.OS;

public static unsafe class Kernel
{
    public const string Version = "0.4.0";

    // Provided by the runtime and valid until shutdown.
    public static BootInfo* Info;
    internal static bool IntegrationTests { get; private set; }

    [KernelEntry]
    public static void Start(BootInfo* info)
    {
        Info = info;
        BootArguments arguments = BootArguments.Parse((byte*)info->CommandLine);
        IntegrationTests = arguments.Test;

        InitializeCoreServices();
        RunRequestedTests();
        InitializeInteractiveServices();
        BootSession.Run(arguments);
    }

    static void InitializeCoreServices()
    {
        BootServices.Run(BootPhase.Console);
        BootSession.ShowBanner();

        Splash.Step("Network", 58);
        BootServices.Run(BootPhase.Core);
    }

    static void RunRequestedTests()
    {
        if (IntegrationTests)
        {
            int failures = SelfTest.Run(true);
            Power.TestExit(failures == 0 ? (byte)0 : (byte)1);
        }

        if (Info->Hosted)
        {
            SelfTest.Run(false);
        }
    }

    static void InitializeInteractiveServices()
    {
        Splash.Step("Disks", 86);
        BootServices.Run(BootPhase.Storage);

        Splash.Step("Keyboard, mouse and clock", 95);
        BootSession.ShowMessageOfTheDay();
        BootServices.Run(BootPhase.Input);
    }
}
