using System.Collections.Concurrent;
using System.Globalization;
using System.Text;
using Translator.Core.Analysis;

namespace Translator.Core.Build;

/// <summary>One translated function's C++ source. <paramref name="Frozen"/>: its text stays as it is
/// (save states re-enter it: <see cref="ResumableFunctionRewriter"/> builds on the complete hand-over).</summary>
public sealed record RegisterTrafficInput(uint Address, string Source, bool Frozen);

public sealed record RegisterTrafficResult(
    IReadOnlyDictionary<uint, string> Sources,
    IReadOnlySet<uint> PreservesNonvolatileFprs,
    IReadOnlyList<string> Notes);

/// <summary>
/// Whole-program removal of register traffic between translated functions.
///
/// The emitter keeps guest registers in C++ locals and hands them over through CpuContext: before a call
/// every register the function writes is stored, after it every register the callee may write is loaded
/// again, and a return stores them all. Function by function it cannot know more, because an indirect call
/// may read and write anything and a callee that saves r31 both reads and writes it. Over the whole program
/// most of those copies can be shown to do nothing, and this pass deletes exactly those lines:
/// <list type="number">
/// <item>Copies between a local and its context slot that already hold the same value. An abstract
/// interpretation follows saved registers through the stack, which proves that a function gives r1, r2, r13,
/// r14-r31, f14-f31 and the condition bits back as it got them: a caller's copies then stay good over the
/// call.</item>
/// <item>Copies nobody reads: liveness over locals and context slots together, across calls and returns, to a
/// whole-program fixed point.</item>
/// </list>
/// Nothing else in the text changes, so what reaches guest memory stays the same. Every form of statement the
/// emitter writes is known here; an unknown one is an error, never a guess.
///
/// Assumed, not proven: native (hand-written) functions follow the PowerPC calling convention, and no stray
/// pointer overwrites the stack slots a function saves its caller's registers in.
/// </summary>
public static partial class RegisterTrafficOptimizer
{
    /// <param name="CarefulBelow">Functions below this address are the SDK's, some of them hand-written.</param>
    /// <param name="Strict">Leftovers count as values: guest memory then ends up the same as without this pass, down
    /// to what functions leave on the stack, so two builds can be compared bit by bit. For tests.</param>
    public sealed record Options(uint CarefulBelow, bool Strict);

    /// <summary>A set of registers: GPRs (bits 0-31) and FPRs (32-63) in A, the condition register's bits as its
    /// value has them in Cr, then XER without the carry, the carry, and CTR in X.</summary>
    internal readonly record struct RegSet(ulong A, uint Cr, uint X)
    {
        public const uint Summary = 1, Carry = 2, Count = 4;
        public static readonly RegSet None = default;
        public static readonly RegSet All = new(ulong.MaxValue, uint.MaxValue, 7);
        public static RegSet Gpr(int index) => new(1UL << index, 0, 0);
        public static RegSet Fpr(int index) => new(1UL << (32 + index), 0, 0);
        public static RegSet Bits(uint mask) => new(0, mask, 0);
        public static RegSet Special(uint mask) => new(0, 0, mask);
        public static RegSet operator |(RegSet a, RegSet b) => new(a.A | b.A, a.Cr | b.Cr, a.X | b.X);
        public static RegSet operator &(RegSet a, RegSet b) => new(a.A & b.A, a.Cr & b.Cr, a.X & b.X);
        public static RegSet operator -(RegSet a, RegSet b) => new(a.A & ~b.A, a.Cr & ~b.Cr, a.X & ~b.X);
        public bool IsEmpty => A == 0 && Cr == 0 && X == 0;
        public bool Contains(RegSet other) => (other - this).IsEmpty;
        public override string ToString() => $"g={(uint)A:X8} f={(uint)(A >> 32):X8} cr={Cr:X8} x={X}";
    }

    private const uint SavedCrBits = 0x00FFF000u;  // cr2-cr4
    /// <summary>What a function gives back unchanged: r1, r2, r13-r31, f14-f31, cr2-cr4, and XER.SO (nothing
    /// compiled ever sets it, and every integer compare reads it).</summary>
    internal static readonly RegSet Saved = new(0xFFFFC000_00000000UL | 0xFFFFE006UL, SavedCrBits, RegSet.Summary);
    private static readonly RegSet BitRegisters = new(0, uint.MaxValue, 7);
    private const int UnknownAddress = -2;
    private const uint VariableArguments = 0x02000000u;
    private const int SavedFprs = 0x40000000;  // "stack offsets" of the leaf_stack_saved_fN_entry variables
    /// <summary>r3, r4, f1: what any caller, the runtime's C++ included, may take from a call.</summary>
    private static readonly RegSet Results = RegSet.Gpr(3) | RegSet.Gpr(4) | RegSet.Fpr(1);
    /// <summary>Always up to date in the context at a call: the runtime builds callback frames below r1 and its
    /// handlers read XER.SO (CxxLinearCodeGenerator.RegisterResidency).</summary>
    private static readonly RegSet AtEveryCall = RegSet.Gpr(1) | RegSet.Special(RegSet.Summary);

    private enum NodeKind : byte { Join, Op, Store, Load, EntryLoad, Call, Return }
    private enum CallKind : byte
    {
        Direct, Native,
        Indirect,       // through a pointer, a tail call included
        TableJump,      // a jump through a table the translator could not resolve, then return: the rest of the function
        StateFree       // values in, values out; not through the context
    }

    /// <summary>What an instruction does to values the interpretation follows.</summary>
    private enum Effect : byte
    {
        None,
        SetSum,         // gpr D = gpr S + Imm
        SetConst,       // gpr D = Imm
        LoadWord,       // gpr D = word at gpr S + Imm
        StoreWord,      // word at gpr S + Imm = gpr D
        LoadDouble,     // fpr D = double at gpr S + Imm
        StoreDouble,    // double at gpr S + Imm = fpr D
        CopyFpr,        // fpr D = fpr S
        Clobber,        // Size bytes at gpr S + Imm = something else
        SaveFpr,        // the translator's own place Imm = fpr D
        LoadSavedFpr,   // fpr D = the translator's own place Imm
        ResolveRange,   // range D = gpr S + Imm
        ReadPair,       // the pair = range D + Imm
        PairFirst,      // gpr D = first word of the pair
        PairSecond,     // gpr D = second word of the pair
        StorePair       // words at range Imm2 + Imm = gpr D, gpr S (-1: something else)
    }

    private sealed class Node
    {
        public NodeKind Kind;
        public CallKind Call;
        public uint Target;                // the function called; Op: the state-free callee a result comes from
        public int Line;
        public int Next = -1;
        public List<int>? To;
        public RegSet Var;                 // Store, Load: the registers copied
        public RegSet UseL, KillL;         // locals read, locals written (whole)
        public RegSet UseC, KillC;         // the same for context slots
        public Effect Effect;
        public int D = -1, S = -1, Imm, Imm2, Size;
        public bool IsJump;                // Call: leaves the function
        public bool IsNever;               // Call: for a selector no jump table has (the runtime stops the game)
        public bool Remove;
    }

    private sealed class Body
    {
        public required uint Address;
        public required bool Frozen;
        public required string[] Lines;
        public readonly List<Node> Nodes = new();
        public int FirstLine, LastLine;    // the body's lines: after '{', up to its '}'
        public int[] DirectTargets = [];   // ordinals of translated callees
        public bool HasIndirectCall;
        public bool IsPiece;               // moves r1 for its caller: no function, the rest of one
        public RegSet Preserved = Saved;   // given back unchanged, as far as known
        public RegSet Strong, Weak;        // context slots read before written (see Live)
        public RegSet Pass;                // slots whose value at entry may still be there at a return
        public RegSet Live;                // slots read after it returns
        public readonly HashSet<int> StackRangeLines = new();
    }

    private readonly record struct Value(byte Kind, uint Data)
    {
        // Kinds: 0 unknown, 1 what register Data held at entry, 2 r1 at entry + Data, 3 the constant Data
        public static readonly Value Unknown = default;
        public static Value Entry(int register) => new(1, (uint)register);
        public static Value Stack(int offset) => new(2, (uint)offset);
        public static Value Const(uint value) => new(3, value);
        public bool IsStack => Kind == 2;
        public int Offset => (int)Data;
    }

    private readonly record struct Slot(int Offset, int Size, Value Value);

    private sealed class State
    {
        public readonly Value[] L = new Value[64];
        public readonly Value[] C = new Value[64];
        public RegSet Equal;                       // local and slot hold the same
        public RegSet EntryL, EntryC;              // condition and XER bits that are still the caller's
        public readonly Dictionary<int, Value> Ranges = new();
        public Value Pair;
        public readonly List<Slot> Slots = new();
        public bool Unreached;                     // behind a call that does not return, as far as known

        public State Clone()
        {
            var copy = new State { Equal = Equal, EntryL = EntryL, EntryC = EntryC, Pair = Pair };
            L.CopyTo(copy.L, 0);
            C.CopyTo(copy.C, 0);
            foreach (var (key, value) in Ranges) copy.Ranges[key] = value;
            copy.Slots.AddRange(Slots);
            return copy;
        }

        public bool Meet(State other)
        {
            var changed = false;
            for (var i = 0; i < 64; ++i)
            {
                if (L[i].Kind != 0 && L[i] != other.L[i]) { L[i] = Value.Unknown; changed = true; }
                if (C[i].Kind != 0 && C[i] != other.C[i]) { C[i] = Value.Unknown; changed = true; }
            }
            var equal = Equal & other.Equal;
            if (equal != Equal) { Equal = equal; changed = true; }
            if (!other.EntryL.Contains(EntryL)) { EntryL &= other.EntryL; changed = true; }
            if (!other.EntryC.Contains(EntryC)) { EntryC &= other.EntryC; changed = true; }
            if (Pair.Kind != 0 && Pair != other.Pair) { Pair = Value.Unknown; changed = true; }
            if (Ranges.Count != 0)
            {
                foreach (var key in Ranges.Keys.ToArray())
                {
                    if (other.Ranges.TryGetValue(key, out var value) && value == Ranges[key]) continue;
                    Ranges.Remove(key);
                    changed = true;
                }
            }
            for (var i = Slots.Count - 1; i >= 0; --i)
            {
                if (other.Slots.Contains(Slots[i])) continue;
                Slots.RemoveAt(i);
                changed = true;
            }
            return changed;
        }

        public void Kill(int offset, int size)
        {
            for (var i = Slots.Count - 1; i >= 0; --i)
                if (Slots[i].Offset < offset + size && offset < Slots[i].Offset + Slots[i].Size) Slots.RemoveAt(i);
        }

        public void Put(int offset, int size, Value value)
        {
            Kill(offset, size);
            if (value.Kind != 0) Slots.Add(new Slot(offset, size, value));
        }

        public Value Get(int offset, int size)
        {
            foreach (var slot in Slots)
                if (slot.Offset == offset && slot.Size == size) return slot.Value;
            return Value.Unknown;
        }

        /// <summary>A callee or a store through a pointer may have written local variables; what stays known are
        /// the places the caller's registers were saved in.</summary>
        public void ForgetVariables()
        {
            for (var i = Slots.Count - 1; i >= 0; --i)
            {
                var value = Slots[i].Value;
                if (value.Kind == 1 && Saved.Contains(new RegSet(1UL << (int)value.Data, 0, 0))) continue;
                Slots.RemoveAt(i);
            }
        }

        public bool HoldsEntry(Value[] file, int index) =>
            index == 1 ? file[1] == Value.Stack(0) : file[index] == Value.Entry(index);
    }

    public static RegisterTrafficResult Optimize(
        IReadOnlyList<RegisterTrafficInput> functions,
        IReadOnlyDictionary<uint, GuestAbiContract> nativeContracts,
        IReadOnlySet<uint> nativeAddresses,
        Options options)
    {
        var notes = new List<string>();
        var bodies = new Body[functions.Count];
        Parallel.For(0, functions.Count, index => bodies[index] = new Parser(functions[index], nativeAddresses).Parse());
        var ordinals = new Dictionary<uint, int>(bodies.Length);
        for (var i = 0; i < bodies.Length; ++i) ordinals[bodies[i].Address] = i;
        Parallel.ForEach(bodies, body =>
        {
            body.DirectTargets = body.Nodes
                .Where(node => (node.Kind == NodeKind.Op || node.Call is CallKind.Direct or CallKind.StateFree) &&
                               node.Target != 0 && ordinals.ContainsKey(node.Target))
                .Select(node => ordinals[node.Target]).Distinct().ToArray();
            body.HasIndirectCall = body.Nodes.Any(static node => node.Kind == NodeKind.Call && node.Call is CallKind.Indirect);
            foreach (var node in body.Nodes)
            {
                // Neither translated nor registered: the runtime reports a missing target and stops.
                if (node.Kind == NodeKind.Call && node.Call == CallKind.Direct && !ordinals.ContainsKey(node.Target))
                    node.Call = CallKind.Native;
            }
        });
        var callers = new List<int>[bodies.Length];
        for (var i = 0; i < bodies.Length; ++i) callers[i] = new List<int>();
        for (var i = 0; i < bodies.Length; ++i)
            foreach (var target in bodies[i].DirectTargets) callers[target].Add(i);

        // ---- 1. What every function gives back unchanged ------------------------------------------------
        // Starts with "everything" and only shrinks: a callee's failure is its callers' too, unless they saved
        // the register themselves.
        var indirectPreserved = Saved;
        var pending = Enumerable.Repeat(true, bodies.Length).ToArray();
        var alone = new RegSet[bodies.Length];
        // Each by itself first (its callees give everything back): what moves r1 is a piece of its callers.
        Parallel.For(0, bodies.Length, i => alone[i] = Interpret(bodies[i], bodies, ordinals, indirectPreserved, finish: false));
        for (var i = 0; i < bodies.Length; ++i) bodies[i].IsPiece = !alone[i].Contains(RegSet.Gpr(1)) && callers[i].Count != 0;
        // (A caller follows a piece into what it calls without depending on it directly, so the end is a whole
        // round in which nothing changed.)
        for (var all = true; ;)
        {
            var work = Enumerable.Range(0, bodies.Length).Where(i => pending[i]).ToArray();
            if (work.Length == 0)
            {
                if (all) break;
                all = true;
                Array.Fill(pending, true);
                continue;
            }
            var found = new RegSet[work.Length];
            var currentIndirect = indirectPreserved;
            Parallel.For(0, work.Length, w =>
                found[w] = Interpret(bodies[work[w]], bodies, ordinals, currentIndirect, finish: false));
            Array.Clear(pending);
            for (var w = 0; w < work.Length; ++w)
            {
                var body = bodies[work[w]];
                var preserved = body.Preserved & found[w];
                if (preserved == body.Preserved) continue;
                all = false;
                body.Preserved = preserved;
                foreach (var caller in callers[work[w]]) pending[caller] = true;
            }
        }
        notes.Add($"{bodies.Count(static body => body.IsPiece):N0} pieces of functions; " +
                  $"{bodies.Count(static body => body.Preserved != Saved):N0} functions do not give everything back");
        for (var i = 0; i < bodies.Length; ++i)
        {
            if (alone[i] == Saved) continue;
            notes.Add($"func_{bodies[i].Address:X8} does not give back {Saved - alone[i]} (direct callers {callers[i].Count}" +
                      $"{(bodies[i].IsPiece ? ", a piece of them" : "")}{(callers[i].Any(caller => bodies[caller].Preserved != Saved) ? ", some neither" : "")})");
        }
        // Calls through a pointer reach compiled functions, which follow the convention. The ones that do not
        // (listed above) are hand-written pieces of the OS reached by direct calls and jumps.
        long storeLines = 0, loadLines = 0, equalStores = 0, equalLoads = 0, deadStores = 0, deadLoads = 0, calls = 0;
        Parallel.ForEach(bodies, body =>
        {
            Interpret(body, bodies, ordinals, indirectPreserved, finish: true);
            long stores = 0, loads = 0, es = 0, el = 0, c = 0;
            foreach (var node in body.Nodes)
            {
                if (node.Kind == NodeKind.Store) { ++stores; if (node.Remove) ++es; }
                else if (node.Kind == NodeKind.Load) { ++loads; if (node.Remove) ++el; }
                else if (node.Kind == NodeKind.Call) ++c;
            }
            Interlocked.Add(ref storeLines, stores);
            Interlocked.Add(ref loadLines, loads);
            Interlocked.Add(ref equalStores, es);
            Interlocked.Add(ref equalLoads, el);
            Interlocked.Add(ref calls, c);
        });

        // ---- 2. What is read later ----------------------------------------------------------------------
        // Grows from "nothing" to the least fixed point. What a function reads goes to its callers, what they read
        // after it returns to the function.
        var summaries = new NativeSummaries(nativeContracts);
        RegSet indirectLive = Results, jumpLive = Results;
        foreach (var body in bodies) body.Live = Results | Saved;
        Array.Fill(pending, true);
        var rounds = 0;
        while (true)
        {
            var work = Enumerable.Range(0, bodies.Length).Where(i => pending[i]).ToArray();
            if (work.Length == 0) break;
            if (++rounds > 400) throw new InvalidOperationException("Register traffic: liveness did not settle.");
            var results = new FlowResult[work.Length];
            Parallel.For(0, work.Length, w => results[w] = Flow(bodies[work[w]], bodies, ordinals, summaries, options, mark: false));
            Array.Clear(pending);
            var (nextLive, nextJump) = (indirectLive, jumpLive);
            for (var w = 0; w < work.Length; ++w)
            {
                var body = bodies[work[w]];
                var result = results[w];
                var (strong, weak, pass) = (body.Strong | result.Strong, body.Weak | result.Weak, body.Pass | result.Pass);
                if (strong != body.Strong || weak != body.Weak || pass != body.Pass)
                {
                    (body.Strong, body.Weak, body.Pass) = (strong, weak, pass);
                    foreach (var caller in callers[work[w]]) pending[caller] = true;
                }
                foreach (var (target, live) in result.CalleeLive)
                {
                    var callee = bodies[target];
                    var merged = callee.Live | live;
                    if (merged == callee.Live) continue;
                    callee.Live = merged;
                    pending[target] = true;
                }
                nextLive |= result.IndirectLive;
                nextJump |= result.JumpLive;
            }
            if (nextLive != indirectLive || nextJump != jumpLive)
            {
                (indirectLive, jumpLive) = (nextLive, nextJump);
                // Compiled code takes only results from a call through a pointer (Strict: whatever it reads after one,
                // leftovers included). A jump through a table leads to a piece of the function, which returns for it:
                // what its callers read then is the piece's business too.
                for (var i = 0; i < bodies.Length; ++i)
                {
                    var merged = bodies[i].Live;
                    if (options.Strict) merged |= indirectLive | jumpLive;
                    else if (bodies[i].IsPiece || callers[i].Count == 0) merged |= jumpLive;
                    if (merged == bodies[i].Live) continue;
                    bodies[i].Live = merged;
                    pending[i] = true;
                }
            }
        }
        Parallel.ForEach(bodies, body =>
        {
            Flow(body, bodies, ordinals, summaries, options, mark: true, (stores, loads) =>
            {
                Interlocked.Add(ref deadStores, stores);
                Interlocked.Add(ref deadLoads, loads);
            });
        });

        // ---- 3. The text without them -------------------------------------------------------------------
        var sources = new ConcurrentDictionary<uint, string>();
        Parallel.ForEach(bodies, body =>
        {
            if (!body.Frozen) sources[body.Address] = Render(body);
        });
        // For a look at: code that reads something else than results after a call through a pointer.
        foreach (var (body, result) in bodies.AsParallel().AsOrdered()
                     .Where(static body => body.HasIndirectCall)
                     .Select(body => (body, Flow(body, bodies, ordinals, summaries, options, mark: false, ownOnly: true))))
        {
            var odd = result.IndirectLive - Results - Saved;
            if (!odd.IsEmpty) notes.Add($"func_{body.Address:X8} reads {odd} after a call through a pointer");
        }
        notes.Insert(0, $"read after calls through a pointer: {indirectLive - Saved}; after jumps: {jumpLive - Saved}");
        notes.Insert(0, string.Create(CultureInfo.InvariantCulture,
            $"{calls:N0} calls; stores to the context {storeLines:N0} -> {storeLines - equalStores - deadStores:N0} " +
            $"({equalStores:N0} held the value, {deadStores:N0} never read), loads {loadLines:N0} -> " +
            $"{loadLines - equalLoads - deadLoads:N0}; {rounds} rounds"));
        var preservesFprs = bodies
            .Where(static body => (Saved - body.Preserved).A >> 32 == 0)
            .Select(static body => body.Address).ToHashSet();
        return new RegisterTrafficResult(sources, preservesFprs, notes);
    }

    /// <summary>What a function called through a pointer may take: the convention's argument registers, and the
    /// registers it saves.</summary>
    private static readonly RegSet IndirectArguments =
        Saved | new RegSet(0x000007F8UL | (0x00003FFEUL << 32), 0x02000000u, 0);

    private sealed class NativeSummaries(IReadOnlyDictionary<uint, GuestAbiContract> contracts)
    {
        /// <summary>A native that takes the whole context, or whose source was not understood: the argument
        /// registers and everything a context switch saves. r0, r11, r12, the condition bits, the carry and CTR
        /// hold nothing at a call in the convention.</summary>
        public static readonly RegSet Anything = IndirectArguments | RegSet.Gpr(0) | RegSet.Gpr(11) | RegSet.Gpr(12);

        public bool TryReads(uint address, out RegSet reads)
        {
            reads = default;
            if (!contracts.TryGetValue(address, out var contract) || contract.HasFullSynchronizationFence) return false;
            reads = new RegSet(
                contract.GprReadBeforeWriteMask | ((ulong)contract.FprReadBeforeWriteMask << 32),
                contract.CrReadBeforeWriteMask != 0 ? uint.MaxValue : 0,
                (contract.ReadsXerBeforeWrite ? RegSet.Summary | RegSet.Carry : 0) | (contract.ReadsCtrBeforeWrite ? RegSet.Count : 0));
            // (a helper it calls may look at the caller's saved registers: gx_transform.cpp does)
            reads |= Saved;
            return true;
        }
    }

    // ------------------------------------------------------------------------------------------------------
    // The interpretation: what locals, context slots and stack slots hold
    // ------------------------------------------------------------------------------------------------------

    private static RegSet PreservedBy(Node call, Body[] bodies, Dictionary<uint, int> ordinals, RegSet indirect) =>
        call.Call switch
        {
            CallKind.Direct => bodies[ordinals[call.Target]].Preserved,
            CallKind.Indirect or CallKind.TableJump => indirect,
            CallKind.Native => call.Target == LoadContextAddress ? RegSet.None : Saved,
            _ => RegSet.All  // state-free: the callee gets and returns values, the context is not its business
        };

    // OSLoadContext (runtime/include/abi_bridge.h kOSLoadContextAddress): the one native that replaces them all.
    private const uint LoadContextAddress = 0x8010AD90u;

    private static bool[] Leaders(List<Node> nodes)
    {
        var leader = new bool[nodes.Count];
        leader[0] = true;
        for (var i = 0; i < nodes.Count; ++i)
        {
            if (nodes[i].To is { } targets) foreach (var target in targets) leader[target] = true;
            if (nodes[i].Next >= 0 && (nodes[i].Next != i + 1 || nodes[i].To is not null)) leader[nodes[i].Next] = true;
        }
        return leader;
    }

    /// <summary>The state before every block of the function, entered with <paramref name="entry"/>.</summary>
    private static State?[] Settle(
        Body body, State entry, bool[] leader, Body[] bodies, Dictionary<uint, int> ordinals, RegSet indirect, Pieces pieces)
    {
        var nodes = body.Nodes;
        var at = new State?[nodes.Count];
        at[0] = entry;
        var work = new SortedSet<int> { 0 };

        void FlowTo(int target, State state)
        {
            if (at[target] is not { } existing)
            {
                at[target] = state.Clone();
                work.Add(target);
            }
            else if (existing.Meet(state)) work.Add(target);
        }

        while (work.Count != 0)
        {
            var i = work.Min;
            work.Remove(i);
            var state = at[i]!.Clone();
            while (true)
            {
                var node = nodes[i];
                Step(node, state, bodies, ordinals, indirect, pieces);
                if (node.Kind == NodeKind.Return || state.Unreached) break;
                if (node.To is { } targets) foreach (var target in targets) FlowTo(target, state);
                if (node.Next < 0) break;
                if (leader[node.Next])
                {
                    FlowTo(node.Next, state);
                    break;
                }
                i = node.Next;
            }
        }
        return at;
    }

    /// <summary>Walks the settled blocks once more, calling <paramref name="visit"/> before each node.</summary>
    private static void Walk(
        Body body, State?[] at, bool[] leader, Body[] bodies, Dictionary<uint, int> ordinals, RegSet indirect, Pieces pieces,
        Action<Node, State> visit)
    {
        var nodes = body.Nodes;
        for (var start = 0; start < nodes.Count; ++start)
        {
            if (at[start] is null) continue;
            var state = at[start]!.Clone();
            for (var i = start; ; i = nodes[i].Next)
            {
                var node = nodes[i];
                visit(node, state);
                if (node.Kind == NodeKind.Return) break;
                Step(node, state, bodies, ordinals, indirect, pieces);
                if (state.Unreached || node.Next < 0 || leader[node.Next]) break;
            }
        }
    }

    /// <summary>The pieces one function's interpretation runs into: each solved once, entered with what all the
    /// ways into it have in common, until neither that nor what it leaves behind changes.</summary>
    private sealed class Pieces
    {
        private readonly SortedDictionary<int, State> _entries = new();
        private readonly Dictionary<int, State> _exits = new();
        public bool Changed;

        public State? Enter(int piece, State state)
        {
            if (!_entries.TryGetValue(piece, out var entry)) { _entries[piece] = state.Clone(); Changed = true; }
            else if (entry.Meet(state)) Changed = true;
            return _exits.GetValueOrDefault(piece);
        }

        public void Solve(Body[] bodies, Dictionary<uint, int> ordinals, RegSet indirect)
        {
            foreach (var piece in _entries.Keys.ToArray())
            {
                var body = bodies[piece];
                var leader = Leaders(body.Nodes);
                var at = Settle(body, _entries[piece].Clone(), leader, bodies, ordinals, indirect, this);
                State? exit = null;
                Walk(body, at, leader, bodies, ordinals, indirect, this, (node, state) =>
                {
                    if (node.Kind != NodeKind.Return) return;
                    if (exit is null) exit = state.Clone();
                    else exit.Meet(state);
                });
                if (exit is null) continue;
                if (!_exits.TryGetValue(piece, out var known)) { _exits[piece] = exit; Changed = true; }
                else if (known.Meet(exit)) Changed = true;
            }
        }
    }

    private static RegSet Interpret(
        Body body, Body[] bodies, Dictionary<uint, int> ordinals, RegSet indirect, bool finish)
    {
        var entry = new State { EntryC = BitRegisters };
        for (var i = 0; i < 64; ++i) entry.C[i] = i == 1 ? Value.Stack(0) : Value.Entry(i);
        var leader = Leaders(body.Nodes);
        var pieces = new Pieces();
        State?[] at;
        do
        {
            pieces.Changed = false;
            at = Settle(body, entry.Clone(), leader, bodies, ordinals, indirect, pieces);
            if (pieces.Changed) pieces.Solve(bodies, ordinals, indirect);
        } while (pieces.Changed);
        var preserved = Saved;
        // Once more over the settled states: what returns give back, and (finish) which copies do nothing.
        Walk(body, at, leader, bodies, ordinals, indirect, pieces, (node, state) =>
        {
            if (node.Kind == NodeKind.Return)
            {
                for (var r = 0; r < 64; ++r)
                {
                    var bit = new RegSet(1UL << r, 0, 0);
                    if (Saved.Contains(bit) && !state.HoldsEntry(state.C, r)) preserved -= bit;
                }
                preserved -= (Saved & BitRegisters) - state.EntryC;
            }
            // With its frame still there it jumps through a table the translator could not resolve: to the rest of
            // the function, not to another one.
            if (finish && node.IsJump && !node.IsNever && state.C[1] != Value.Stack(0)) node.Call = CallKind.TableJump;
            if (!finish || body.Frozen) return;
            if (node.Kind is NodeKind.Store or NodeKind.Load)
            {
                // What already agrees is not copied, for all that follows: a copy before this one that made it
                // agree is then still needed as long as this one would have been.
                node.Var -= state.Equal;
                node.Remove = node.Var.IsEmpty;
            }
            if (node.Effect == Effect.ResolveRange && node.S >= 0 && state.L[node.S].IsStack)
                body.StackRangeLines.Add(node.Line);
        });
        return preserved;
    }

    private static void Step(Node node, State state, Body[] bodies, Dictionary<uint, int> ordinals, RegSet indirect, Pieces pieces)
    {
        switch (node.Kind)
        {
            case NodeKind.Store:
                Copy(node.Var, state.L, state.C);
                state.EntryC = (state.EntryC - node.Var) | (state.EntryL & node.Var);
                state.Equal |= node.Var;
                return;
            case NodeKind.Load:
            case NodeKind.EntryLoad:
                Copy(node.Var, state.C, state.L);
                state.EntryL = (state.EntryL - node.Var) | (state.EntryC & node.Var);
                state.Equal |= node.Var;
                return;
            case NodeKind.Call when node.IsNever:
                state.Unreached = true;
                return;
            case NodeKind.Call when node.Call != CallKind.StateFree:
            {
                // A piece of this function the translator cut off (the cases of a jump table are entry points to it)
                // ends with this function's epilogue: follow it from the state here.
                if (node.Call == CallKind.Direct && bodies[ordinals[node.Target]].IsPiece)
                {
                    var inside = new State { EntryC = state.EntryC };
                    state.C.CopyTo(inside.C, 0);
                    inside.Slots.AddRange(state.Slots);
                    if (pieces.Enter(ordinals[node.Target], inside) is not { } left)
                    {
                        state.Unreached = true;  // not known to return yet
                        return;
                    }
                    left.C.CopyTo(state.C, 0);
                    state.EntryC = left.EntryC;
                    state.Slots.Clear();
                    state.Slots.AddRange(left.Slots);
                    state.Equal = RegSet.None;
                    for (var i = 0; i < 64; ++i) Match(state, i);
                    state.ForgetVariables();
                    return;
                }
                // Volatile slots hold whatever the callee (or a mod's hook in its place) left there.
                var lost = RegSet.All - PreservedBy(node, bodies, ordinals, indirect);
                Forget(lost, state.C);
                state.EntryC -= lost;
                state.Equal -= lost;
                state.ForgetVariables();
                return;
            }
        }

        if (node.Kind == NodeKind.Call) state.ForgetVariables();

        // Read what the effect needs before the registers it writes are forgotten.
        Value Address(int register, int offset) =>
            register == UnknownAddress ? Value.Unknown
            : register < 0 ? Value.Const((uint)offset)
            : state.L[register].Kind == 2 ? Value.Stack(state.L[register].Offset + offset)
            : state.L[register].Kind == 3 ? Value.Const(state.L[register].Data + (uint)offset)
            : Value.Unknown;
        var result = Value.Unknown;
        switch (node.Effect)
        {
            case Effect.SetSum:
                result = node.Imm == 0 ? state.L[node.S] : Address(node.S, node.Imm);
                break;
            case Effect.SetConst:
                result = Value.Const((uint)node.Imm);
                break;
            case Effect.CopyFpr:
                result = state.L[32 + node.S];
                break;
            case Effect.LoadWord:
                if (Address(node.S, node.Imm) is { IsStack: true } word) result = state.Get(word.Offset, 4);
                break;
            case Effect.LoadDouble:
                if (Address(node.S, node.Imm) is { IsStack: true } wide) result = state.Get(wide.Offset, 8);
                break;
            case Effect.PairFirst:
                if (state.Pair.IsStack) result = state.Get(state.Pair.Offset, 4);
                break;
            case Effect.PairSecond:
                if (state.Pair.IsStack) result = state.Get(state.Pair.Offset + 4, 4);
                break;
            case Effect.StoreWord:
                if (Address(node.S, node.Imm) is { IsStack: true } to) state.Put(to.Offset, 4, state.L[node.D]);
                else state.ForgetVariables();
                break;
            case Effect.StoreDouble:
                if (Address(node.S, node.Imm) is { IsStack: true } toWide) state.Put(toWide.Offset, 8, state.L[32 + node.D]);
                else state.ForgetVariables();
                break;
            case Effect.SaveFpr:
                state.Put(SavedFprs + node.Imm * 8, 8, state.L[32 + node.D]);
                break;
            case Effect.LoadSavedFpr:
                result = state.Get(SavedFprs + node.Imm * 8, 8);
                break;
            case Effect.Clobber:
                if (Address(node.S, node.Imm) is { IsStack: true } over) state.Kill(over.Offset, node.Size);
                else state.ForgetVariables();
                break;
            case Effect.ResolveRange:
                state.Ranges[node.D] = Address(node.S, node.Imm);
                break;
            case Effect.ReadPair:
                state.Pair = state.Ranges.TryGetValue(node.D, out var range) && range.IsStack
                    ? Value.Stack(range.Offset + node.Imm) : Value.Unknown;
                break;
            case Effect.StorePair:
                if (state.Ranges.TryGetValue(node.Imm2, out var target) && target.IsStack)
                {
                    state.Put(target.Offset + node.Imm, 4, node.D >= 0 ? state.L[node.D] : Value.Unknown);
                    state.Put(target.Offset + node.Imm + 4, 4, node.S >= 0 ? state.L[node.S] : Value.Unknown);
                }
                else state.ForgetVariables();
                break;
        }
        var killed = node.KillL;
        if (node.Target != 0 && node.Kind == NodeKind.Op && ordinals.TryGetValue(node.Target, out var twin))
            killed -= bodies[twin].Preserved;
        Forget(killed, state.L);
        Forget(node.KillC, state.C);
        state.EntryL -= killed;
        state.EntryC -= node.KillC;
        state.Equal -= killed | node.KillC;
        switch (node.Effect)
        {
            case Effect.SetSum or Effect.SetConst or Effect.LoadWord or Effect.PairFirst or Effect.PairSecond:
                state.L[node.D] = result;
                Match(state, node.D);
                break;
            case Effect.LoadDouble or Effect.CopyFpr or Effect.LoadSavedFpr:
                state.L[32 + node.D] = result;
                Match(state, 32 + node.D);
                break;
        }
    }

    /// <summary>A local that got a known value back may hold what its context slot holds.</summary>
    private static void Match(State state, int index)
    {
        if (state.L[index].Kind != 0 && state.L[index] == state.C[index]) state.Equal |= new RegSet(1UL << index, 0, 0);
    }

    private static void Copy(RegSet set, Value[] from, Value[] to)
    {
        for (var rest = set.A; rest != 0; rest &= rest - 1)
        {
            var index = System.Numerics.BitOperations.TrailingZeroCount(rest);
            to[index] = from[index];
        }
    }

    private static void Forget(RegSet set, Value[] file)
    {
        for (var rest = set.A; rest != 0; rest &= rest - 1)
            file[System.Numerics.BitOperations.TrailingZeroCount(rest)] = Value.Unknown;
    }

    // ------------------------------------------------------------------------------------------------------
    // Liveness of locals and context slots
    // ------------------------------------------------------------------------------------------------------

    private sealed record FlowResult(
        RegSet Strong, RegSet Weak, RegSet Pass, List<(int Target, RegSet Live)> CalleeLive, RegSet IndirectLive, RegSet JumpLive);

    /// <summary>What is live before a node: in locals and in context slots, strongly and weakly; and through which
    /// of them what is read after the function returns still comes by here.
    ///
    /// Compiled code sets a call's arguments after the call before it, or hands on its own: a volatile register not
    /// set since then holds leftovers, whatever the callee reads (a call through a pointer may take any argument
    /// register, a printf saves all of them). So what callees read is weak and keeps a register alive only back to
    /// the last call, its results excepted; what the function's own instructions read is strong. In the SDK's code,
    /// part of it hand-written, what a callee's own instructions read counts as strong too.</summary>
    private struct Live
    {
        public RegSet StrongL, StrongC, WeakL, WeakC, PassL, PassC;

        public void Join(in Live other)
        {
            StrongL |= other.StrongL; StrongC |= other.StrongC;
            WeakL |= other.WeakL; WeakC |= other.WeakC;
            PassL |= other.PassL; PassC |= other.PassC;
        }

        public readonly bool Same(in Live other) =>
            StrongL == other.StrongL && StrongC == other.StrongC && WeakL == other.WeakL && WeakC == other.WeakC &&
            PassL == other.PassL && PassC == other.PassC;

        /// <summary>The slots read after a call returns, as far as the callee can have left something there.</summary>
        public readonly RegSet AfterCall => StrongC | (WeakC & Results);
    }

    private static FlowResult Flow(
        Body body, Body[] bodies, Dictionary<uint, int> ordinals, NativeSummaries natives, Options options,
        bool mark, Action<long, long>? count = null, bool ownOnly = false)
    {
        var nodes = body.Nodes;
        var live = new Live[nodes.Count];
        var careful = options.Strict || body.Address < options.CarefulBelow;
        var exit = ownOnly ? RegSet.None : body.Live;

        Live Out(Node node)
        {
            Live result = default;
            if (node.Next >= 0) result = live[node.Next];
            if (node.To is { } targets) foreach (var target in targets) result.Join(live[target]);
            return result;
        }

        void Uses(Node node, out RegSet strong, out RegSet weak, out RegSet pass)
        {
            switch (node.Call)
            {
                case CallKind.Direct:
                    var callee = bodies[ordinals[node.Target]];
                    (strong, weak, pass) = (callee.Strong, callee.Weak, callee.Pass);
                    break;
                case CallKind.Native:
                    pass = RegSet.All;
                    if (natives.TryReads(node.Target, out strong)) weak = default;
                    else (strong, weak) = (default, options.Strict ? RegSet.All : NativeSummaries.Anything);  // (a saved context)
                    break;
                case CallKind.Indirect: (strong, weak, pass) = (default, IndirectArguments | RegSet.Bits(VariableArguments), RegSet.All); break;
                case CallKind.TableJump: (strong, weak, pass) = (default, RegSet.All, RegSet.All); break;
                default: (strong, weak, pass) = (default, default, RegSet.All); break;
            }
            // The registers a function saves are stored by its callees: real reads, always.
            var saved = (strong | weak) & Saved;
            // (what tests cr1's EQ bit first takes variable arguments: it saves every register they may be in)
            if (!careful || (strong.Cr & VariableArguments) != 0) { weak |= strong; strong = default; }
            if (options.Strict) { strong |= weak; weak = default; }
            strong |= saved | AtEveryCall;
            weak -= strong;
        }

        bool changed;
        do
        {
            changed = false;
            for (var i = nodes.Count - 1; i >= 0; --i)
            {
                var node = nodes[i];
                var now = Out(node);
                switch (node.Kind)
                {
                    case NodeKind.Return:
                        now = new Live { PassC = RegSet.All };
                        if (mark) now.StrongC = exit;
                        break;
                    case NodeKind.Store when !node.Remove:
                        now.StrongL |= now.StrongC & node.Var; now.StrongC -= node.Var;
                        now.WeakL |= now.WeakC & node.Var; now.WeakC -= node.Var;
                        now.PassL |= now.PassC & node.Var; now.PassC -= node.Var;
                        break;
                    case NodeKind.EntryLoad:
                    case NodeKind.Load when !node.Remove:
                        now.StrongC |= now.StrongL & node.Var; now.StrongL -= node.Var;
                        now.WeakC |= now.WeakL & node.Var; now.WeakL -= node.Var;
                        now.PassC |= now.PassL & node.Var; now.PassL -= node.Var;
                        break;
                    case NodeKind.Call:
                        Uses(node, out var strong, out var weak, out var pass);
                        now.StrongC = strong | (now.AfterCall & pass) | node.UseC;
                        now.PassC &= pass;
                        now.WeakC = weak;
                        now.StrongL |= node.Call == CallKind.StateFree && ordinals.TryGetValue(node.Target, out var called)
                            ? node.UseL - (BitRegisters - (bodies[called].Strong | bodies[called].Weak)) : node.UseL;
                        break;
                    case NodeKind.Op:
                        // (condition and carry bits a state-free callee hands back may be the ones it was given)
                        var killed = node.Target != 0 && ordinals.TryGetValue(node.Target, out var twin)
                            ? node.KillL - (bodies[twin].Pass & BitRegisters) : node.KillL;
                        now.StrongL = (now.StrongL - killed) | node.UseL;
                        now.StrongC = (now.StrongC - node.KillC) | node.UseC;
                        now.WeakL -= killed; now.WeakC -= node.KillC;
                        now.PassL -= killed; now.PassC -= node.KillC;
                        break;
                }
                if (now.Same(live[i])) continue;
                live[i] = now;
                changed = true;
            }
        } while (changed);

        if (mark)
        {
            if (!body.Frozen) Mark(body, live, options, Out, count);
            return new FlowResult(default, default, default, [], default, default);
        }

        var callees = new Dictionary<int, RegSet>();
        RegSet indirect = default, jump = default;
        foreach (var node in nodes)
        {
            if (node.Kind != NodeKind.Call) continue;
            var next = Out(node);
            var after = next.AfterCall | (next.PassC & exit);
            if (node.Call == CallKind.Direct)
            {
                var ordinal = ordinals[node.Target];
                callees[ordinal] = callees.GetValueOrDefault(ordinal) | after;
            }
            else if (node.Call == CallKind.Indirect) indirect |= after;
            else if (node.Call == CallKind.TableJump) jump |= after;
        }
        return new FlowResult(live[0].StrongC, live[0].WeakC, live[0].PassC,
            callees.Select(static pair => (pair.Key, pair.Value)).ToList(), indirect, jump);
    }

    /// <summary>Marks the copies nobody reads, and the ones of leftovers: a volatile register the function did not set
    /// since its last call.</summary>
    private static void Mark(Body body, Live[] live, Options options, Func<Node, Live> after, Action<long, long>? count)
    {
        var nodes = body.Nodes;
        long stores = 0, loads = 0;
        foreach (var node in nodes)
        {
            if (node.Remove || node.Kind is not (NodeKind.Store or NodeKind.Load)) continue;
            var next = after(node);
            var read = node.Kind == NodeKind.Store ? next.StrongC | next.WeakC
                : next.StrongL | (next.WeakL & Results) | (options.Strict ? next.WeakL : RegSet.None);
            if (!(read & node.Var).IsEmpty) continue;
            node.Remove = true;
            if (node.Kind == NodeKind.Store) ++stores; else ++loads;
        }
        if (!options.Strict)
        {
            // Forward: locals that hold leftovers on every way here.
            var leftovers = new RegSet[nodes.Count];
            Array.Fill(leftovers, RegSet.All);
            leftovers[0] = RegSet.None;
            var work = new SortedSet<int> { 0 };
            var seen = new bool[nodes.Count];
            seen[0] = true;
            while (work.Count != 0)
            {
                var i = work.Min;
                work.Remove(i);
                var node = nodes[i];
                var now = leftovers[i];
                switch (node.Kind)
                {
                    case NodeKind.Call when node.Call != CallKind.StateFree: now |= RegSet.All - Saved - after(node).AfterCall; break;
                    case NodeKind.EntryLoad: now = RegSet.None; break;
                    case NodeKind.Load when !node.Remove: now -= node.Var; break;
                    case NodeKind.Op: now -= node.KillL; break;
                }
                FlowTo(node.Next);
                if (node.To is { } targets) foreach (var target in targets) FlowTo(target);

                void FlowTo(int target)
                {
                    if (target < 0) return;
                    var met = leftovers[target] & now;
                    if (seen[target] && met == leftovers[target]) return;
                    seen[target] = true;
                    leftovers[target] = met;
                    work.Add(target);
                }
            }
            for (var i = 0; i < nodes.Count; ++i)
            {
                var node = nodes[i];
                if (node.Remove || node.Kind != NodeKind.Store || !seen[i]) continue;
                var next = after(node);
                // (strongly read ones stay: the function's own code or the SDK's takes them as they are)
                if (!((next.StrongC | (next.WeakC - leftovers[i])) & node.Var).IsEmpty) continue;
                node.Remove = true;
                ++stores;
            }
        }
        count?.Invoke(stores, loads);
    }

    private static string Render(Body body)
    {
        var removed = new HashSet<int>();
        foreach (var node in body.Nodes) if (node.Remove) removed.Add(node.Line);
        if (removed.Count == 0 && body.StackRangeLines.Count == 0) return string.Join('\n', body.Lines);
        var text = new StringBuilder(body.Lines.Sum(static line => line.Length + 1));
        for (var i = 0; i < body.Lines.Length; ++i)
        {
            if (removed.Contains(i)) continue;
            var line = body.Lines[i];
            if (body.StackRangeLines.Contains(i))
                line = line.Replace("MemoryInline::ResolveRangeHost(", "MemoryInline::ResolveStackRangeHost(", StringComparison.Ordinal);
            text.Append(line);
            if (i + 1 < body.Lines.Length) text.Append('\n');
        }
        return text.ToString();
    }
}
