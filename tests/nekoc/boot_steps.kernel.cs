using Nekotia;

public static class BootTest
{
    [KernelEntry]
    public static void Start() => BootServices.Run(BootPhase.Core);

    [BootStep(BootPhase.Core, 10)]
    static void First() { }

    [BootStep(BootPhase.Input, 10)]
    static void SameOrderInDifferentPhase() { }

    [BootStep(BootPhase.Core, 10)]
    static void Duplicate() { } // error NEKO0005

    [BootStep(BootPhase.Core, 20)]
    static void WithArgument(int value) { } // error NEKO0005

    [BootStep(BootPhase.Core, 30)]
    static int WithResult() => 0; // error NEKO0005

    [BootStep((BootPhase)999, 40)]
    static void UndefinedPhase() { } // error NEKO0005
}
