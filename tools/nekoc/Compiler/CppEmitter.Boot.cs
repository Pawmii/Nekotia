using Microsoft.CodeAnalysis;

namespace Nekotia.Compiler;

sealed partial class CppEmitter
{
    IMethodSymbol? _bootRunner;
    readonly SortedDictionary<(int Phase, int Order), IMethodSymbol> _bootSteps = [];

    void FindBootSteps()
    {
        var services = _compilation.GetTypeByMetadataName("Nekotia.BootServices");
        _bootRunner = services?.GetMembers("Run").OfType<IMethodSymbol>().FirstOrDefault(m => m.IsExtern);
        var phases = _compilation.GetTypeByMetadataName("Nekotia.BootPhase")?.GetMembers()
            .OfType<IFieldSymbol>().Select(field => field.ConstantValue).OfType<int>().ToHashSet();

        foreach (var method in AllTypes().SelectMany(type => type.GetMembers().OfType<IMethodSymbol>()))
        {
            if (Symbols.Attr(method, "BootStep") is not { ConstructorArguments: [{ Value: int phase }, { Value: int order }] })
                continue;

            var location = method.Locations.FirstOrDefault();
            if (!method.IsStatic || !method.ReturnsVoid || method.Parameters.Length != 0 ||
                method.IsGenericMethod || method.IsExtern || Symbols.NativeName(method) is not null ||
                method.MethodKind != MethodKind.Ordinary)
            {
                _diag.Error("NEKO0005", "[BootStep] requires a static void method with no parameters and a body", location);
                continue;
            }

            if (_bootRunner is null || phases?.Contains(phase) != true)
            {
                _diag.Error("NEKO0005", "[BootStep] requires a defined BootPhase and BootServices.Run", location);
                continue;
            }

            if (!_bootSteps.TryAdd((phase, order), method))
            {
                var previous = _bootSteps[(phase, order)];
                _diag.Error("NEKO0005", $"boot order {order} in this phase is already used by {previous.ToDisplayString()}", location);
            }
        }
    }

    void EmitBootRunner(CodeWriter writer)
    {
        writer.OpenBrace("void BootServices::Run(BootPhase phase)");
        writer.OpenBrace("switch (phase)");
        foreach (var group in _bootSteps.GroupBy(step => step.Key.Phase))
        {
            writer.Line($"case static_cast<BootPhase>({group.Key}):");
            foreach (var step in group)
            {
                var method = step.Value;
                writer.Line($"    {Qualified(method.ContainingType)}::{Symbols.Escape(method.Name)}();");
            }
            writer.Line("    break;");
        }
        writer.Line("default: break;");
        writer.CloseBrace();
        writer.CloseBrace();
    }
}
