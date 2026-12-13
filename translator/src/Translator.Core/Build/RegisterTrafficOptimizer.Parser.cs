using System.Globalization;

namespace Translator.Core.Build;

public static partial class RegisterTrafficOptimizer
{
    /// <summary>Reads one function as CxxLinearCodeGenerator writes it (one statement a line, labels, gotos, if /
    /// else, switch) into nodes with the registers each line names. Throws on anything else.</summary>
    private sealed class Parser(RegisterTrafficInput input, IReadOnlySet<uint> nativeAddresses)
    {
        private readonly string[] _lines = input.Source.Replace("\r\n", "\n", StringComparison.Ordinal).Split('\n');
        private readonly Dictionary<string, int> _labels = new(StringComparer.Ordinal);
        private readonly List<(int Node, string Label)> _gotos = new();
        private List<Node> _nodes = null!;
        private int _line;

        private enum BlockKind { Plain, If, Else, Switch }
        private sealed class Block { public BlockKind Kind; public int Node; public List<int> Ends = new(); public bool HasDefault; }

        /// <summary>Functions and macros an ordinary statement may use: none of them touches the general,
        /// floating-point or condition registers in the context (the ones given ctx read quantization registers).</summary>
        private static readonly HashSet<string> KnownFunctions = new(StringComparer.Ordinal)
        {
            "static_cast", "SetCRResident", "SetCRFloatResident", "PpcSetPairedFprInline", "PpcRotl32Inline",
            "PpcBitCastToU32Inline", "PPC_PsToScalarInline", "PpcForceSingleValueInline", "PpcBitCastToFloatInline",
            "PPC_PsFromScalarInline", "PpcFmulsInline", "PpcFmaddInline", "PpcFnmsubInline", "PpcCrLogicalResident",
            "PPC_CntlzwInline", "PPC_Fnmsubs", "PPC_Fnmadds", "PPC_Fmadds", "PPC_Fmsubs", "PPC_Slw", "PPC_Srw", "PPC_Sraw",
            "PPC_Frsqrte", "PPC_Fres", "PPC_Fctiwz", "PPC_Fctiw", "PPC_FprLowWordInline", "PPC_Fsel", "PPC_Divwu", "PPC_Divw",
            "GX_HLE_FIFO_WriteFloat", "GX_HLE_FIFO_Write8", "GX_HLE_FIFO_Write16", "GX_HLE_FIFO_Write32",
            "GX_HLE_FIFO_WriteBurst", "std::fabs", "PPC_WriteSpr", "PPC_ReadSpr", "PPC_Mftb", "PPC_Mftbu", "memset_zero_32",
            "PPC_StoreHalfwordByteReverse", "PPC_LoadWordByteReverse", "PpcGetPs0Inline", "PpcGetPs1Inline", "OTHERM_TAP",
            "PPC_PsSel", "PPC_Mtfsf", "PPC_Mffs", "PPC_Mtfsb1", "PPC_TrapWord", "OthermStateFreeAbiEnabled",
            "IsBaseTranslatedCpuTargetActive", "if", "switch"
        };

        private static bool IsKnownFunction(ReadOnlySpan<char> name)
        {
            if (name.StartsWith("MemoryInline::", StringComparison.Ordinal)) return true;
            if (name.StartsWith("PPC_Ps", StringComparison.Ordinal) && name.EndsWith("Inline", StringComparison.Ordinal)) return true;
            return KnownFunctions.Contains(name.ToString());
        }

        private static bool TakesContextForQuantization(ReadOnlySpan<char> name) =>
            name.StartsWith("PPC_PsqL", StringComparison.Ordinal) || name.StartsWith("PPC_PsqSt", StringComparison.Ordinal);

        private InvalidOperationException Unknown(string what) =>
            new($"Register traffic: func_{input.Address:X8}: {what}: '{_lines[Math.Min(_line, _lines.Length - 1)].Trim()}' " +
                "(RegisterTrafficOptimizer.Parser.cs has to know every statement the emitter writes)");

        public Body Parse()
        {
            var header = $"void func_{input.Address:X8}(CpuContext* OTHERM_RESTRICT ctx)";
            var headerLine = Array.FindIndex(_lines, line => line.Contains(header, StringComparison.Ordinal));
            if (headerLine < 0 || _lines[headerLine + 1] != "{") throw Unknown("no function header");
            var body = new Body { Address = input.Address, Frozen = input.Frozen, Lines = _lines };
            _nodes = body.Nodes;
            var blocks = new Stack<Block>();
            body.FirstLine = headerLine + 2;
            for (_line = body.FirstLine; ; ++_line)
            {
                if (_line >= _lines.Length) throw Unknown("the function does not end");
                var text = _lines[_line].AsSpan().Trim();
                if (text.IsEmpty || text.StartsWith("//", StringComparison.Ordinal)) continue;
                if (text is "}" && blocks.Count == 0) break;
                Line(text, blocks);
            }
            body.LastLine = _line;
            if (_nodes.Count == 0 || _nodes[^1].Next >= 0 || _nodes[^1].Kind == NodeKind.Join) Add(NodeKind.Return).Next = -1;
            for (var i = 0; i < _nodes.Count; ++i)
                if (_nodes[i].Next >= _nodes.Count) throw Unknown("control flow runs off the function");
            foreach (var (node, label) in _gotos)
            {
                if (!_labels.TryGetValue(label, out var target)) throw Unknown($"no label {label}");
                (_nodes[node].To ??= new List<int>()).Add(target);
            }
            return body;
        }

        private Node Add(NodeKind kind)
        {
            var node = new Node { Kind = kind, Line = _line, Next = _nodes.Count + 1 };
            _nodes.Add(node);
            return node;
        }

        private void Line(ReadOnlySpan<char> text, Stack<Block> blocks)
        {
            if (text is "{")
            {
                blocks.Push(new Block { Kind = BlockKind.Plain });
                return;
            }
            if (text is "}")
            {
                var block = blocks.Pop();
                if (block.Kind == BlockKind.Plain) return;
                var join = _nodes.Count;
                Add(NodeKind.Join);
                if (block.Kind == BlockKind.If) _nodes[block.Node].To!.Add(join);
                if (block.Kind == BlockKind.Switch && !block.HasDefault) _nodes[block.Node].To!.Add(join);
                foreach (var end in block.Ends) _nodes[end].To!.Add(join);
                return;
            }
            if (text is "} else {")
            {
                var block = blocks.Peek();
                if (block.Kind != BlockKind.If) throw Unknown("else without if");
                var jump = _nodes.Count;
                Add(NodeKind.Join).Next = -1;
                _nodes[jump].To = new List<int>();
                var start = _nodes.Count;
                Add(NodeKind.Join);
                _nodes[block.Node].To!.Add(start);
                block.Kind = BlockKind.Else;
                block.Ends.Add(jump);
                return;
            }
            if (text[^1] == '{')
            {
                var isSwitch = text.StartsWith("switch (", StringComparison.Ordinal);
                if (!isSwitch && !text.StartsWith("if (", StringComparison.Ordinal)) throw Unknown("unknown block");
                blocks.Push(new Block { Kind = isSwitch ? BlockKind.Switch : BlockKind.If, Node = _nodes.Count });
                var node = Add(NodeKind.Op);
                node.To = new List<int>();
                if (isSwitch) node.Next = -1;
                if (text.StartsWith("if (!MemoryInline::WriteResolvedPair", StringComparison.Ordinal)) StorePair(text, node);
                // (whether the state-free twin of a callee may be used: constants and switches only)
                if (!text.StartsWith("if (OthermStateFreeAbiEnabled(", StringComparison.Ordinal)) Scan(text[..^1], node);
                return;
            }
            if (text[^1] == ':')
            {
                var index = _nodes.Count;
                Add(NodeKind.Join);
                if (text is "default:" || text.StartsWith("case ", StringComparison.Ordinal))
                {
                    var block = blocks.Peek();
                    if (block.Kind != BlockKind.Switch) throw Unknown("case outside a switch");
                    _nodes[block.Node].To!.Add(index);
                    block.HasDefault |= text is "default:";
                    return;
                }
                _labels.Add(text[..^1].ToString(), index);
                return;
            }
            if (text[^1] != ';') throw Unknown("unknown line");
            if (text.StartsWith("goto ", StringComparison.Ordinal))
            {
                _gotos.Add((_nodes.Count, text[5..^1].ToString()));
                Add(NodeKind.Join).Next = -1;
                return;
            }
            if (text is "return;")
            {
                Add(NodeKind.Return).Next = -1;
                return;
            }
            if (text is "break;")
            {
                var block = blocks.FirstOrDefault(static candidate => candidate.Kind == BlockKind.Switch) ?? throw Unknown("break outside a switch");
                block.Ends.Add(_nodes.Count);
                var node = Add(NodeKind.Join);
                node.Next = -1;
                node.To = new List<int>();
                return;
            }
            Statement(text[..^1]);
        }

        // ---- statements --------------------------------------------------------------------------------

        private void Statement(ReadOnlySpan<char> text)
        {
            if (text.StartsWith("ctx->", StringComparison.Ordinal) && TryStore(text)) return;
            if (TryLoad(text)) return;
            if (TryCall(text)) return;

            var node = Add(NodeKind.Op);
            var rest = text;
            if (rest.StartsWith("SetCRResident(cr, xer, ", StringComparison.Ordinal))
            {
                rest = rest["SetCRResident(cr, xer, ".Length..];
                node.KillL = RegSet.Bits(Field(ref rest));
                node.UseL = RegSet.Special(RegSet.Summary);
                Scan(rest, node);
                return;
            }
            if (rest.StartsWith("SetCRFloatResident(cr, ", StringComparison.Ordinal))
            {
                rest = rest["SetCRFloatResident(cr, ".Length..];
                node.KillL = RegSet.Bits(Field(ref rest));
                Scan(rest, node);
                return;
            }
            if (rest.StartsWith("cr = PpcCrLogicalResident(cr, ", StringComparison.Ordinal))
            {
                rest = rest["cr = PpcCrLogicalResident(cr, ".Length..];
                Span<int> operands = stackalloc int[4];
                for (var i = 0; i < 4; ++i) operands[i] = CastNumber(ref rest, i == 3);
                // crxor x,x / creqv x,x and the like give a constant
                var constant = operands[2] == operands[3] && (operands[0] & 7) is 1 or 2 or 5 or 6;
                if (!constant) node.UseL = RegSet.Bits(Bit(operands[2]) | Bit(operands[3]));
                node.KillL = RegSet.Bits(Bit(operands[1]));
                return;
                static uint Bit(int index) => 1u << (31 - (index & 31));
            }
            if (rest.StartsWith("xer = (xer & 0xDFFFFFFFu) | ", StringComparison.Ordinal))
            {
                node.KillL = RegSet.Special(RegSet.Carry);
                Scan(rest["xer = (xer & 0xDFFFFFFFu) | ".Length..], node);
                return;
            }
            if (rest.StartsWith("PpcSetPairedFprInline(f", StringComparison.Ordinal))
            {
                rest = rest["PpcSetPairedFprInline(".Length..];
                var comma = rest.IndexOf(',');
                if (!TryFpr(rest[..comma], out var register)) throw Unknown("unknown paired destination");
                node.KillL = RegSet.Fpr(register);
                Scan(rest[(comma + 1)..], node);
                return;
            }
            var equals = rest.IndexOf(" = ", StringComparison.Ordinal);
            if (equals > 0)
            {
                var left = rest[..equals];
                var right = rest[(equals + 3)..];
                if (TryLocal(left, out var written))
                {
                    node.KillL = written;
                    // What a state-free callee hands back: the register as the same function's other form leaves it.
                    var twin = right.IndexOf("state_free_result_", StringComparison.Ordinal);
                    if (twin >= 0)
                        node.Target = uint.Parse(right.Slice(twin + "state_free_result_".Length, 8), NumberStyles.HexNumber, CultureInfo.InvariantCulture);
                    Scan(right, node);
                    SetEffect(left, right, node);
                    return;
                }
                if (left.StartsWith("ctx->", StringComparison.Ordinal))
                {
                    if (TryContext(left, out var slot, out var length) && length == left.Length) node.KillC = slot;
                    else if (!IsOtherContextField(left)) throw Unknown("unknown context field");
                    Scan(right, node);
                    return;
                }
                // A temporary: its declaration or its value.
                if (TrySavedFprName(left, out var saved))
                {
                    node.Effect = Effect.SaveFpr;
                    node.Imm = saved;
                    if (!right.EndsWith(".d", StringComparison.Ordinal) || !TryFpr(right[..^2], out node.D)) throw Unknown("unknown saved register");
                }
                if (left.StartsWith("guest_range_", StringComparison.Ordinal)) ResolveRange(left, right, node);
                else if (right.StartsWith("MemoryInline::ReadResolvedPair", StringComparison.Ordinal))
                {
                    node.Effect = Effect.ReadPair;
                    var arguments = Arguments(right);
                    node.D = right.StartsWith("MemoryInline::ReadResolvedPair32(", StringComparison.Ordinal) ? RangeIndex(arguments[0]) : -1;
                    node.Imm = Number(arguments[1]);
                }
                Scan(right, node);
                return;
            }
            if (rest.StartsWith("uint8_t otherm_fifo_burst_", StringComparison.Ordinal)) return;  // a buffer's declaration
            StoreEffect(rest, node);
            Scan(rest, node);
        }

        /// <summary>leaf_stack_saved_fN_entry: the translator's own place for a register a leaf function saves.</summary>
        private static bool TrySavedFprName(ReadOnlySpan<char> text, out int register)
        {
            const string prefix = "leaf_stack_saved_", suffix = "_entry";
            register = -1;
            return text.StartsWith(prefix, StringComparison.Ordinal) && text.EndsWith(suffix, StringComparison.Ordinal) &&
                   TryFpr(text[prefix.Length..^suffix.Length], out register);
        }

        private static bool IsOtherContextField(ReadOnlySpan<char> text) =>
            text is "ctx->lr" or "ctx->srr0" or "ctx->srr1" or "ctx->msr" or "ctx->hid0" or "ctx->hid1" or "ctx->hid2" ||
            text.StartsWith("ctx->gqr[", StringComparison.Ordinal);

        private bool TryStore(ReadOnlySpan<char> text)
        {
            var equals = text.IndexOf(" = ", StringComparison.Ordinal);
            if (equals < 0 || !TryContext(text[..equals], out var slot, out var length) || length != equals) return false;
            var value = text[(equals + 3)..];
            if (!TryWholeLocal(value, out var local) || local != slot) return false;
            Add(NodeKind.Store).Var = slot;
            return true;
        }

        private bool TryLoad(ReadOnlySpan<char> text)
        {
            var declared = false;
            if (text.StartsWith("uint32_t ", StringComparison.Ordinal)) { declared = true; text = text[9..]; }
            else if (text.StartsWith("PPC_FPR ", StringComparison.Ordinal)) { declared = true; text = text[8..]; }
            var equals = text.IndexOf(" = ", StringComparison.Ordinal);
            if (equals < 0 || !TryWholeLocal(text[..equals], out var local)) return false;
            var value = text[(equals + 3)..];
            if (!TryContext(value, out var slot, out var length) || length != value.Length || slot != local)
                return declared ? throw Unknown("a register declared with another value") : false;
            Add(declared ? NodeKind.EntryLoad : NodeKind.Load).Var = slot;
            return true;
        }

        private bool TryCall(ReadOnlySpan<char> text)
        {
            if (text.StartsWith("InvokeDirectCpu<0x", StringComparison.Ordinal))
            {
                if (!text.EndsWith("u>(ctx)", StringComparison.Ordinal)) throw Unknown("unknown direct call");
                var node = Add(NodeKind.Call);
                node.Target = uint.Parse(text.Slice("InvokeDirectCpu<0x".Length, 8), NumberStyles.HexNumber, CultureInfo.InvariantCulture);
                node.Call = nativeAddresses.Contains(node.Target) ? CallKind.Native : CallKind.Direct;
                return true;
            }
            if (text.StartsWith("InvokeIndirectCpu(", StringComparison.Ordinal) || text.StartsWith("InvokeIndirectJump(", StringComparison.Ordinal))
            {
                if (!text.EndsWith(", ctx)", StringComparison.Ordinal)) throw Unknown("unknown indirect call");
                var node = Add(NodeKind.Call);
                node.Call = CallKind.Indirect;
                node.IsJump = text.StartsWith("InvokeIndirectJump(", StringComparison.Ordinal);
                node.IsNever = node.IsJump && IsUnlistedCase();
                Scan(text[(text.IndexOf('(') + 1)..^6], node);
                return true;
            }
            if (text.Contains("_statefree", StringComparison.Ordinal))
            {
                var node = Add(NodeKind.Call);
                node.Call = CallKind.StateFree;
                var call = text;
                if (call.StartsWith("const auto state_free_result_", StringComparison.Ordinal)) call = call[(call.IndexOf(" = ", StringComparison.Ordinal) + 3)..];
                if (!call.StartsWith("func_", StringComparison.Ordinal)) throw Unknown("unknown state-free call");
                node.Target = uint.Parse(call.Slice("func_".Length, 8), NumberStyles.HexNumber, CultureInfo.InvariantCulture);
                Scan(call[(call.IndexOf('(') + 1)..^1], node);
                return true;
            }
            return false;
        }

        /// <summary>Whether this line is what a resolved jump table does with a selector it does not list: never, the
        /// game checks the index first.</summary>
        private bool IsUnlistedCase()
        {
            for (var line = _line - 1; ; --line)
            {
                var text = _lines[line].AsSpan().Trim();
                if (text is "default:") return true;
                if (!text.StartsWith("ctx->", StringComparison.Ordinal)) return false;
            }
        }

        // ---- effects -----------------------------------------------------------------------------------

        private void SetEffect(ReadOnlySpan<char> left, ReadOnlySpan<char> right, Node node)
        {
            if (TryGpr(left, out var gpr))
            {
                if (TryAddress(right, out var source, out var offset)) Set(Effect.SetSum, gpr, source, offset);
                else if (TryNumber(right, out var value)) Set(Effect.SetConst, gpr, -1, value);
                else if (right is "resolved_pair.first") Set(Effect.PairFirst, gpr, -1, 0);
                else if (right is "resolved_pair.second") Set(Effect.PairSecond, gpr, -1, 0);
                else if (right.StartsWith("MemoryInline::FlatRead32(", StringComparison.Ordinal) ||
                         right.StartsWith("MemoryInline::ReadResolved32(", StringComparison.Ordinal))
                {
                    if (TryAddress(Arguments(right)[^1], out source, out offset)) Set(Effect.LoadWord, gpr, source, offset);
                }
                return;
            }
            if (!left.EndsWith(".d", StringComparison.Ordinal) || !TryFpr(left[..^2], out var fpr)) return;
            if (TrySavedFprName(right, out var saved)) { Set(Effect.LoadSavedFpr, fpr, -1, saved); return; }
            if (right.EndsWith(".d", StringComparison.Ordinal) && TryFpr(right[..^2], out var other)) Set(Effect.CopyFpr, fpr, other, 0);
            else if (right.StartsWith("MemoryInline::FlatReadFloat64(", StringComparison.Ordinal) ||
                     right.StartsWith("MemoryInline::ReadResolvedFloat64(", StringComparison.Ordinal))
            {
                if (TryAddress(Arguments(right)[^1], out var source, out var offset)) Set(Effect.LoadDouble, fpr, source, offset);
            }

            void Set(Effect effect, int destination, int source, int immediate)
            {
                node.Effect = effect;
                node.D = destination;
                node.S = source;
                node.Imm = immediate;
            }
        }

        private void StoreEffect(ReadOnlySpan<char> text, Node node)
        {
            var paren = text.IndexOf('(');
            if (paren < 0) throw Unknown("unknown statement");
            var name = text[..paren];
            var flat = name.StartsWith("MemoryInline::FlatWrite", StringComparison.Ordinal);
            if (!flat && !name.StartsWith("MemoryInline::WriteResolved", StringComparison.Ordinal))
            {
                if (name.StartsWith("PPC_PsqSt", StringComparison.Ordinal) || name is "memset_zero_32" or "PPC_StoreHalfwordByteReverse")
                {
                    node.Effect = Effect.Clobber;
                    node.S = UnknownAddress;
                }
                return;
            }
            var arguments = Arguments(text);
            var address = arguments[flat ? 0 : 2];
            var value = arguments[^1];
            node.Size = name.EndsWith("Float64", StringComparison.Ordinal) ? 8
                : name.EndsWith("Float32", StringComparison.Ordinal) || name.EndsWith("32", StringComparison.Ordinal) ? 4
                : name.EndsWith("16", StringComparison.Ordinal) ? 2
                : name.EndsWith("8", StringComparison.Ordinal) ? 1 : throw Unknown("unknown store");
            node.Effect = Effect.Clobber;
            if (!TryAddress(address, out node.S, out node.Imm)) { node.S = UnknownAddress; return; }
            if (node.Size == 4 && !name.EndsWith("Float32", StringComparison.Ordinal) && TryGpr(value, out var gpr))
            {
                node.Effect = Effect.StoreWord;
                node.D = gpr;
            }
            else if (node.Size == 8 && value.EndsWith(".d", StringComparison.Ordinal) && TryFpr(value.AsSpan(..^2), out var fpr))
            {
                node.Effect = Effect.StoreDouble;
                node.D = fpr;
            }
        }

        private void ResolveRange(ReadOnlySpan<char> left, ReadOnlySpan<char> right, Node node)
        {
            if (!right.StartsWith("MemoryInline::ResolveRangeHost(", StringComparison.Ordinal)) throw Unknown("unknown range");
            var arguments = Arguments(right);
            node.Effect = Effect.ResolveRange;
            node.D = RangeIndex(left.ToString());
            if (!TryAddress(arguments[0], out node.S, out node.Imm)) node.S = UnknownAddress;
            node.Imm += Number(arguments[1]);
        }

        private void StorePair(ReadOnlySpan<char> text, Node node)
        {
            node.Effect = Effect.StorePair;
            node.S = node.D = -1;
            var start = text.IndexOf("WriteResolvedPair", StringComparison.Ordinal);
            var arguments = Arguments(text[start..^3]);
            node.Imm2 = RangeIndex(arguments[0]);
            node.Imm = Number(arguments[1]);
            const string high = "((static_cast<uint64_t>(static_cast<uint32_t>(", middle = ")) << 32) | static_cast<uint32_t>(";
            var value = arguments[2].AsSpan();
            if (!text[start..].StartsWith("WriteResolvedPair32(", StringComparison.Ordinal) || !value.StartsWith(high, StringComparison.Ordinal)) return;
            value = value[high.Length..];
            var split = value.IndexOf(middle, StringComparison.Ordinal);
            if (split < 0) return;
            if (TryGpr(value[..split], out var first)) node.D = first;
            if (TryGpr(value[(split + middle.Length)..^2], out var second)) node.S = second;
        }

        // ---- pieces ------------------------------------------------------------------------------------

        /// <summary>The arguments of the call the text starts with (it has to end with that call).</summary>
        private List<string> Arguments(ReadOnlySpan<char> text)
        {
            var result = new List<string>(4);
            int depth = 0, angle = 0;
            var start = text.IndexOf('(') + 1;
            for (var i = start; i < text.Length; ++i)
            {
                var c = text[i];
                if (c is '(' or '[') ++depth;
                else if (c == ']') --depth;
                else if (c == '<' && text[i - 1] != ' ' && text[i - 1] != '<') ++angle;  // not a shift or a comparison
                else if (c == '>' && angle > 0) --angle;
                else if (c == ')')
                {
                    if (depth == 0)
                    {
                        result.Add(text[start..i].Trim().ToString());
                        return result;
                    }
                    --depth;
                }
                else if (c == ',' && depth == 0 && angle == 0)
                {
                    result.Add(text[start..i].Trim().ToString());
                    start = i + 1;
                }
            }
            throw Unknown("unbalanced arguments");
        }

        private uint Field(ref ReadOnlySpan<char> rest)
        {
            // "0, " or (paired-single compares) "static_cast<uint32_t>(0) & 7u, "
            var comma = rest.IndexOf(',');
            var name = rest[..comma];
            const string cast = "static_cast<uint32_t>(", masked = ") & 7u";
            if (name.StartsWith(cast, StringComparison.Ordinal) && name.EndsWith(masked, StringComparison.Ordinal))
                name = name[cast.Length..^masked.Length];
            if (name.Length != 1 || name[0] is < '0' or > '7') throw Unknown("unknown condition field");
            rest = rest[(comma + 1)..];
            return 0xF0000000u >> (4 * (name[0] - '0'));
        }

        private int CastNumber(ref ReadOnlySpan<char> rest, bool last)
        {
            const string cast = "static_cast<uint32_t>(";
            if (!rest.StartsWith(cast, StringComparison.Ordinal)) throw Unknown("unknown condition operand");
            var end = rest.IndexOf(')');
            var value = Number(rest[cast.Length..end].ToString());
            rest = last ? default : rest[(end + 3)..];
            return value;
        }

        private int RangeIndex(string name) =>
            name.StartsWith("guest_range_", StringComparison.Ordinal) &&
            int.TryParse(name.AsSpan("guest_range_".Length), NumberStyles.None, CultureInfo.InvariantCulture, out var index)
                ? index : throw Unknown("unknown range name");

        private int Number(string text) => TryNumber(text, out var value) ? value : throw Unknown("a number expected");

        private static bool TryNumber(ReadOnlySpan<char> text, out int value)
        {
            if (text.EndsWith("u", StringComparison.Ordinal)) text = text[..^1];
            if (text.StartsWith("0x", StringComparison.Ordinal))
            {
                var ok = uint.TryParse(text[2..], NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture, out var hex);
                value = (int)hex;
                return ok;
            }
            if (long.TryParse(text, NumberStyles.AllowLeadingSign, CultureInfo.InvariantCulture, out var wide) && wide is >= int.MinValue and <= uint.MaxValue)
            {
                value = (int)wide;
                return true;
            }
            value = 0;
            return false;
        }

        /// <summary>rN, (rN + offset)</summary>
        private static bool TryAddress(ReadOnlySpan<char> text, out int register, out int offset)
        {
            offset = 0;
            if (TryGpr(text, out register)) return true;
            if (text.Length < 8 || text[0] != '(' || text[^1] != ')') return false;
            text = text[1..^1];
            var plus = text.IndexOf(" + ", StringComparison.Ordinal);
            return plus > 0 && TryGpr(text[..plus], out register) && TryNumber(text[(plus + 3)..], out offset);
        }

        private static bool TryGpr(ReadOnlySpan<char> text, out int index) => TryIndexed(text, 'r', out index);
        private static bool TryFpr(ReadOnlySpan<char> text, out int index) => TryIndexed(text, 'f', out index);

        private static bool TryIndexed(ReadOnlySpan<char> text, char prefix, out int index)
        {
            index = -1;
            if (text.Length is < 2 or > 3 || text[0] != prefix || !char.IsAsciiDigit(text[1])) return false;
            index = text[1] - '0';
            if (text.Length == 3)
            {
                if (!char.IsAsciiDigit(text[2])) return false;
                index = index * 10 + (text[2] - '0');
            }
            return index < 32;
        }

        private static bool TryWholeLocal(ReadOnlySpan<char> text, out RegSet set)
        {
            if (TryGpr(text, out var gpr)) { set = RegSet.Gpr(gpr); return true; }
            if (TryFpr(text, out var fpr)) { set = RegSet.Fpr(fpr); return true; }
            set = text switch
            {
                "cr" => RegSet.Bits(uint.MaxValue),
                "xer" => RegSet.Special(RegSet.Summary | RegSet.Carry),
                "ctr" => RegSet.Special(RegSet.Count),
                _ => default
            };
            return !set.IsEmpty;
        }

        /// <summary>A register as the target of an assignment: the whole of it (an FPR is one 64-bit value).</summary>
        private static bool TryLocal(ReadOnlySpan<char> text, out RegSet set)
        {
            if (text.EndsWith(".d", StringComparison.Ordinal)) text = text[..^2];
            else if (text.EndsWith(".raw", StringComparison.Ordinal)) text = text[..^4];
            return TryWholeLocal(text, out set);
        }

        /// <summary>The context slot the text starts with, and how much of the text names it.</summary>
        private static bool TryContext(ReadOnlySpan<char> text, out RegSet set, out int length)
        {
            set = default;
            length = 0;
            if (!text.StartsWith("ctx->", StringComparison.Ordinal)) return false;
            var field = text[5..];
            if (field.StartsWith("gpr[", StringComparison.Ordinal) || field.StartsWith("fpr[", StringComparison.Ordinal))
            {
                var end = field.IndexOf(']');
                if (!int.TryParse(field[4..end], NumberStyles.None, CultureInfo.InvariantCulture, out var index) || index > 31) return false;
                set = field[0] == 'g' ? RegSet.Gpr(index) : RegSet.Fpr(index);
                length = 5 + end + 1;
                if (text[length..].StartsWith(".d", StringComparison.Ordinal)) length += 2;
                else if (text[length..].StartsWith(".raw", StringComparison.Ordinal)) length += 4;
                return true;
            }
            var stop = 0;
            while (stop < field.Length && (char.IsAsciiLetterOrDigit(field[stop]) || field[stop] == '_')) ++stop;
            length = 5 + stop;
            return TryWholeLocal(field[..stop], out set);
        }

        /// <summary>The registers an expression reads.</summary>
        private void Scan(ReadOnlySpan<char> text, Node node)
        {
            for (var i = 0; i < text.Length;)
            {
                var c = text[i];
                if (c == '"') throw Unknown("a string");
                if (!char.IsAsciiLetter(c) && c != '_')
                {
                    // numbers, with their suffixes and hexadecimal digits
                    if (char.IsAsciiDigit(c)) { while (i < text.Length && (char.IsAsciiLetterOrDigit(text[i]) || text[i] == '.')) ++i; continue; }
                    ++i;
                    continue;
                }
                var start = i;
                while (i < text.Length && (char.IsAsciiLetterOrDigit(text[i]) || text[i] == '_' ||
                                           (text[i] == ':' && i + 2 < text.Length && (text[i + 1] == ':' || text[i - 1] == ':')))) ++i;
                var word = text[start..i];
                if (start > 0 && text[start - 1] == '.') continue;       // .d, .raw, .first
                if (word is "ctx")
                {
                    if (!text[i..].StartsWith("->", StringComparison.Ordinal))
                    {
                        // Handed on whole: only to the quantized loads and stores.
                        var open = text[..start].LastIndexOf('(');
                        var name = open < 0 ? default : FunctionName(text[..open]);
                        if (!TakesContextForQuantization(name)) throw Unknown("the context handed to an unknown function");
                        continue;
                    }
                    if (TryContext(text[start..], out var slot, out var length)) node.UseC |= slot;
                    else
                    {
                        length = 5;
                        while (start + length < text.Length && (char.IsAsciiLetterOrDigit(text[start + length]) || text[start + length] is '[' or ']')) ++length;
                        if (!IsOtherContextField(text.Slice(start, length))) throw Unknown("unknown context field");
                    }
                    i = start + length;
                    continue;
                }
                if (word is "cr")
                {
                    var mask = uint.MaxValue;
                    if (text[i..].StartsWith(" & 0x", StringComparison.Ordinal))
                        mask = uint.Parse(text.Slice(i + 5, 8), NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture);
                    node.UseL |= RegSet.Bits(mask);
                    continue;
                }
                if (word is "xer")
                {
                    node.UseL |= RegSet.Special(text[i..].StartsWith(" >> 29) & 1u", StringComparison.Ordinal)
                        ? RegSet.Carry : RegSet.Summary | RegSet.Carry);
                    continue;
                }
                if (TryWholeLocal(word, out var local)) { node.UseL |= local; continue; }
                // A call: name( or name<...>(
                if (i == text.Length || IsKnownFunction(word)) continue;
                var close = text[i] == '<' ? text[i..].IndexOf('>') + 1 : 0;
                if (i + close < text.Length && text[i + close] == '(') throw Unknown($"unknown function {word}");
            }
        }

        private static ReadOnlySpan<char> FunctionName(ReadOnlySpan<char> before)
        {
            var end = before.Length;
            if (end > 0 && before[end - 1] == '>') end = before.LastIndexOf('<');
            var start = end;
            while (start > 0 && (char.IsAsciiLetterOrDigit(before[start - 1]) || before[start - 1] is '_' or ':')) --start;
            return before[start..end];
        }
    }
}
