using Translator.Core.Analysis;
using Translator.Core.Build;
using Xunit;

namespace Translator.Tests;

/// <summary>Small programs in the emitter's form: which register copies go, and which have to stay.</summary>
public sealed class RegisterTrafficOptimizerTests
{
    private const uint Caller = 0x80500000u, Callee = 0x80500100u, Second = 0x80500200u;

    private static string Function(uint address, string registers, string body)
    {
        var loads = string.Concat(registers.Split(' ', StringSplitOptions.RemoveEmptyEntries).Select(static register =>
            register[0] == 'r' ? $"    uint32_t {register} = ctx->gpr[{register[1..]}];\n"
            : register[0] == 'f' ? $"    PPC_FPR {register} = ctx->fpr[{register[1..]}];\n"
            : $"    uint32_t {register} = ctx->{register};\n"));
        return $"#include \"abi_bridge.h\"\n\nextern \"C\" void func_{address:X8}(CpuContext* OTHERM_RESTRICT ctx)\n{{\n{loads}\n" +
               $"    goto loc_{address:X8};\n\nloc_{address:X8}:\n{{\n{string.Concat(body.Trim().Split('\n').Select(static line => "    " + line.Trim() + "\n"))}" +
               "}\n\n}\n";
    }

    private static IReadOnlyDictionary<uint, string> Run(bool strict, params (uint Address, string Source)[] functions) =>
        RegisterTrafficOptimizer.Optimize(
            functions.Select(static function => new RegisterTrafficInput(function.Address, function.Source, false)).ToArray(),
            new Dictionary<uint, GuestAbiContract>(), new HashSet<uint>(),
            new RegisterTrafficOptimizer.Options(CarefulBelow: 0x80380000u, strict)).Sources;

    /// <summary>Saves r31, uses it, puts it back: what every compiled function does.</summary>
    private static string Saves(uint address) => Function(address, "r1 r3 r31", """
        MemoryInline::FlatWriteRam32((r1 + -16), r1);
        r1 = (r1 + -16);
        MemoryInline::FlatWriteRam32((r1 + 12), r31);
        r31 = r3;
        r3 = (r31 + 1);
        r31 = MemoryInline::FlatRead32((r1 + 12));
        r1 = (r1 + 16);
        ctx->gpr[1] = r1;
        ctx->gpr[3] = r3;
        ctx->gpr[31] = r31;
        return;
        """);

    private static string CallsTwice(string between = "r3 = r31;") => Function(Caller, "r1 r3 r31", $"""
        MemoryInline::FlatWriteRam32((r1 + -16), r1);
        r1 = (r1 + -16);
        MemoryInline::FlatWriteRam32((r1 + 12), r31);
        r31 = r3;
        ctx->gpr[1] = r1;
        ctx->gpr[3] = r3;
        ctx->gpr[31] = r31;
        InvokeDirectCpu<0x{Callee:X8}u>(ctx);
        r1 = ctx->gpr[1];
        r3 = ctx->gpr[3];
        r31 = ctx->gpr[31];
        {between}
        ctx->gpr[1] = r1;
        ctx->gpr[3] = r3;
        ctx->gpr[31] = r31;
        InvokeDirectCpu<0x{Callee:X8}u>(ctx);
        r1 = ctx->gpr[1];
        r3 = ctx->gpr[3];
        r31 = ctx->gpr[31];
        r31 = MemoryInline::FlatRead32((r1 + 12));
        r1 = (r1 + 16);
        ctx->gpr[1] = r1;
        ctx->gpr[3] = r3;
        ctx->gpr[31] = r31;
        return;
        """);

    private static int Count(string text, string line) => text.Split('\n').Count(candidate => candidate.Trim() == line);

    [Fact]
    public void RegistersTheCalleeRestoresAreNotCopiedAgain()
    {
        var result = Run(false, (Caller, CallsTwice()), (Callee, Saves(Callee)));
        var caller = result[Caller];
        // Still in their locals after both calls.
        Assert.Equal(0, Count(caller, "r1 = ctx->gpr[1];"));
        Assert.Equal(0, Count(caller, "r31 = ctx->gpr[31];"));
        // Before the first call and at the return; the second call finds them in place.
        Assert.Equal(2, Count(caller, "ctx->gpr[1] = r1;"));
        Assert.Equal(2, Count(caller, "ctx->gpr[31] = r31;"));
        // The first call gets the caller's own argument, untouched in the context; the second one a new value. Neither
        // result is used here, and the last one goes on to the caller's caller where it is.
        Assert.Equal(1, Count(caller, "ctx->gpr[3] = r3;"));
        Assert.Equal(0, Count(caller, "r3 = ctx->gpr[3];"));
        // The callee never changed the context's r1 and r31.
        Assert.Equal(0, Count(result[Callee], "ctx->gpr[1] = r1;"));
        Assert.Equal(0, Count(result[Callee], "ctx->gpr[31] = r31;"));
        Assert.Equal(1, Count(result[Callee], "ctx->gpr[3] = r3;"));
    }

    [Fact]
    public void ARegisterTheCalleeDoesNotRestoreIsReadBack()
    {
        var breaks = Function(Callee, "r3 r31", """
            r31 = (r3 + 1);
            ctx->gpr[31] = r31;
            return;
            """);
        var caller = Run(false, (Caller, CallsTwice()), (Callee, breaks))[Caller];
        Assert.Equal(1, Count(caller, "r31 = ctx->gpr[31];"));  // after the first call: the second one takes it
        Assert.Equal(0, Count(caller, "r1 = ctx->gpr[1];"));
    }

    [Fact]
    public void AResultThatIsUsedIsReadBack()
    {
        var caller = Run(false, (Caller, CallsTwice("r3 = (r3 + r31);")), (Callee, Saves(Callee)))[Caller];
        Assert.Equal(1, Count(caller, "r3 = ctx->gpr[3];"));
    }

    [Fact]
    public void TheFirstOfTwoEqualStoresStays()
    {
        // The second store finds the value in place, the first one is overwritten before anything reads it as far as
        // the text shows: dropping both would lose the value.
        var source = Function(Caller, "r3 r4", """
            r3 = (r4 + 1);
            ctx->gpr[3] = r3;
            r4 = 5;
            ctx->gpr[3] = r3;
            return;
            """);
        Assert.Equal(1, Count(Run(false, (Caller, source))[Caller], "ctx->gpr[3] = r3;"));
    }

    [Fact]
    public void LeftoversAreStoredOnlyInStrictMode()
    {
        // The callee reads r7; the caller set it before the call in between, which may have changed it.
        var reads = Function(Second, "r3 r7", """
            r3 = (r7 + 1);
            ctx->gpr[3] = r3;
            return;
            """);
        var caller = Function(Caller, "r3 r7", $"""
            r7 = 9;
            ctx->gpr[7] = r7;
            InvokeDirectCpu<0x{Callee:X8}u>(ctx);
            r3 = 1;
            ctx->gpr[3] = r3;
            ctx->gpr[7] = r7;
            InvokeDirectCpu<0x{Second:X8}u>(ctx);
            r3 = ctx->gpr[3];
            return;
            """);
        Assert.Equal(0, Count(Run(false, (Caller, caller), (Callee, Saves(Callee)), (Second, reads))[Caller], "ctx->gpr[7] = r7;"));
        Assert.Equal(1, Count(Run(true, (Caller, caller), (Callee, Saves(Callee)), (Second, reads))[Caller], "ctx->gpr[7] = r7;"));
    }

    [Fact]
    public void ACarryNobodyReadsIsNotStored()
    {
        // addic and the like change XER's carry; SO, which every compare reads, stays what it was.
        var source = Function(Caller, "r3 xer", """
            xer = (xer & 0xDFFFFFFFu) | (ppcCarry << 29);
            r3 = 0;
            ctx->gpr[3] = r3;
            ctx->xer = xer;
            return;
            """);
        Assert.Equal(0, Count(Run(false, (Caller, source))[Caller], "ctx->xer = xer;"));
    }

    [Fact]
    public void AnUnknownStatementIsAnError()
    {
        var source = Function(Caller, "r3", """
            r3 = PPC_SomethingNew(r3);
            return;
            """);
        var error = Assert.ThrowsAny<Exception>(() => Run(false, (Caller, source)));
        Assert.Contains("PPC_SomethingNew", error.ToString(), StringComparison.Ordinal);
    }

    [Fact]
    public void AFrozenFunctionKeepsItsText()
    {
        var result = RegisterTrafficOptimizer.Optimize(
            [new RegisterTrafficInput(Caller, CallsTwice(), true), new RegisterTrafficInput(Callee, Saves(Callee), false)],
            new Dictionary<uint, GuestAbiContract>(), new HashSet<uint>(),
            new RegisterTrafficOptimizer.Options(0x80380000u, false));
        Assert.False(result.Sources.ContainsKey(Caller));
        Assert.True(result.Sources.ContainsKey(Callee));
    }
}
