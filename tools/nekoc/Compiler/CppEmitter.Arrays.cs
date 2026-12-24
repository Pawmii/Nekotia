using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace Nekotia.Compiler;

sealed partial class CppEmitter
{
    // The owner stays in its declaring block. Array parameters borrow that owner,
    // so neither fields, return values nor reassignment can outlive its storage.
    string ArrayType(IArrayTypeSymbol array, SyntaxNode? at)
    {
        var element = array.ElementType;
        if (!array.IsSZArray || !(TypeMapper.IsNumeric(element) || TypeMapper.IsFloating(element) ||
            element.SpecialType is SpecialType.System_Boolean or SpecialType.System_String || element.TypeKind == TypeKind.Enum))
        {
            _diag.Error("NEKO0201", "expected a one-dimensional array of primitives, strings or enums", at?.GetLocation());
            return "void";
        }
        return $"::neko::user::Array<{Map(element, at)}>";
    }

    void LocalArray(CodeWriter w, VariableDeclarationSyntax declaration, IArrayTypeSymbol array)
    {
        var type = ArrayType(array, declaration.Type);
        if (type == "void")
            return;
        foreach (var v in declaration.Variables)
        {
            var name = Symbols.Escape(v.Identifier.Text);
            var value = v.Initializer?.Value;
            var init = value switch
            {
                ArrayCreationExpressionSyntax a => a.Initializer,
                ImplicitArrayCreationExpressionSyntax a => a.Initializer,
                InitializerExpressionSyntax a => a,
                _ => null
            };
            if (init is not null)
            {
                w.Line($"{type} {name}({init.Expressions.Count});");
                for (int i = 0; i < init.Expressions.Count; i++)
                    w.Line($"{name}[{i}] = {ExprAs(init.Expressions[i])};");
            }
            else if (value is ArrayCreationExpressionSyntax { Type.RankSpecifiers: [{ Sizes: [var size] }] })
                w.Line($"{type} {name}({Expr(size)});");
            else
                Unsupported(v, "uninitialised or aliased arrays", "declare a local with new T[length] or an array initializer");
        }
    }
}
