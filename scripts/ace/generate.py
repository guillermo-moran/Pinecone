"""Generate the ahead-of-time ACE handler vocabulary. Run after editing patterns.ace."""
import hashlib
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEST = HERE.parents[1] / 'Dependencies/Pinecone64/Sources/ARM64VizNative/ace'
EXPRESSIONS = {
    'ADDI': 'x[o.rn] + ace_immediate(o)',
    'SUBI': 'x[o.rn] - ace_immediate(o)',
    'ADD': 'x[o.rn] + x[o.rm]',
    'SUB': 'x[o.rn] - x[o.rm]',
    'MUL': 'x[o.rn] * x[o.rm]',
    'ORR': 'x[o.rn] | x[o.rm]',
    'SMULL': 'ace_sign_extend(x[o.rn], 32) * ace_sign_extend(x[o.rm], 32)',
    'LSRI': 'ace_narrow(x[o.rn], o) >> o.shift',
    'ASRI': 'ace_asr(x[o.rn], o)',
    'SUB_ASR': 'x[o.rn] - ace_asr(x[o.rm], o)',
    'MOV': 'x[o.rm]',
    'MOVZ': 'ace_immediate(o)',
    'MOVK': 'ace_insert_half(x[o.rd], o)',
    'ADD_LSL': 'x[o.rn] + (x[o.rm] << o.shift)',
    'AND': 'x[o.rn] & x[o.rm]',
    'EOR': 'x[o.rn] ^ x[o.rm]',
}

# Architectural effects are derived from ordered operations, never supplied
# by the pattern author. Each permitted control-flow form ends the token.
ARCH_PATTERNS = {
    ('ADRP', 'ADDI'): 'ACE_EFFECT_PC_READ',
    ('CMPI', 'BCOND'): 'ACE_EFFECT_NZCV | ACE_EFFECT_BRANCH | ACE_EFFECT_PC_READ',
    ('CMPR', 'BCOND'): 'ACE_EFFECT_NZCV | ACE_EFFECT_BRANCH | ACE_EFFECT_PC_READ',
    ('MUL', 'CMPR', 'BCOND'): 'ACE_EFFECT_NZCV | ACE_EFFECT_BRANCH | ACE_EFFECT_PC_READ',
}

# GPR operands have operation-local W/X width unless qualified here. Register
# 31 is admitted only by the explicit alias decoding in ace_normalize.
OPERANDS = {
    'ADDI': ('rd:write', 'rn:read', 'imm:u12_lsl0_12'),
    'SUBI': ('rd:write', 'rn:read', 'imm:u12_lsl0_12'),
    'MOV': ('rd:write', 'rm:read'),
    'MOVZ': ('rd:write', 'imm:u16_lane'),
    'MOVK': ('rd:read_write', 'imm:u16_lane'),
    'SMULL': ('rd:write_x', 'rn:read_w', 'rm:read_w'),
    'LSRI': ('rd:write', 'rn:read', 'shift:in_width'),
    'ASRI': ('rd:write', 'rn:read', 'shift:in_width'),
    'SUB_ASR': ('rd:write', 'rn:read', 'rm:read', 'shift:in_width'),
    'ADD_LSL': ('rd:write', 'rn:read', 'rm:read', 'shift:in_width'),
    'ADRP': ('rd:write_x', 'pc:read_page', 'offset:s21_pages'),
    'CMPI': ('rn:read', 'imm:u12_lsl0_12', 'nzcv:write'),
    'CMPR': ('rn:read', 'rm:read', 'nzcv:write'),
    'BCOND': ('cond:u4', 'nzcv:read', 'offset:s19_words', 'pc:conditional_branch'),
    **dict.fromkeys(('ADD', 'SUB', 'MUL', 'ORR', 'AND', 'EOR'), ('rd:write', 'rn:read', 'rm:read')),
}


def operand_guards(kinds, folded):
    if folded:
        return [f'ops[{i}].rd == ops[0].rd && ops[{i}].width == ops[0].width'
                for i in range(1, len(kinds))]
    if kinds == ('ADRP', 'ADDI'):
        return ['ops[1].rn == ops[0].rd && ops[1].width == 64']
    return []


def read_patterns():
    patterns = []
    seen = set()
    for line in (HERE / 'patterns.ace').read_text().splitlines():
        fields = line.partition('#')[0].split()
        if not fields:
            continue
        token = int(fields.pop(0))
        if token > 127:
            raise ValueError('ACE token exceeds the native counter capacity (127)')
        const = fields[0] == 'CONST'
        if const:
            fields.pop(0)
        kinds = tuple(fields)
        if token != len(patterns) + 1 or kinds in seen or not 2 <= len(kinds) <= 4:
            raise ValueError(f'Invalid or duplicate pattern: {line}')
        if const and kinds != ('MOVZ',) + ('MOVK',) * (len(kinds) - 1):
            raise ValueError(f'Unsupported constant pattern: {line}')
        if not const and kinds not in ARCH_PATTERNS and any(kind not in EXPRESSIONS for kind in kinds):
            raise ValueError(f'Unsupported register operation: {line}')
        seen.add(kinds)
        patterns.append((token, const, kinds))
    return patterns


# Independent A64 encodings for generated differential inputs. The reference engine
# supplies expected architectural state when the harness runs.
FIXTURE_BASE = {
    'ADDI': 0x11000000, 'SUBI': 0x51000000,
    'ADD': 0x0b000000, 'SUB': 0x4b000000,
    'MUL': 0x1b007c00, 'ORR': 0x2a000000,
    'AND': 0x0a000000, 'EOR': 0x4a000000,
    'MOV': 0x2a0003e0, 'ADD_LSL': 0x0b000000,
    'SMULL': 0x9b207c00, 'LSRI': 0x53000000,
    'ASRI': 0x13000000, 'SUB_ASR': 0x4b800000,
    'MOVZ': 0x52800000, 'MOVK': 0x72800000,
}


def fixture_words(kinds, fold, variant):
    if kinds == ('ADRP', 'ADDI'):
        pages = (0, -1, 0xfffff, -0x100000)[variant] & 0x1fffff
        destination = (3, 30, 7, 0)[variant]
        result = destination if variant % 2 else 11
        base = 0x90000000 | ((pages & 3) << 29) | ((pages >> 2) << 5) | destination
        add = 0x91000000 | ((variant & 1) << 22) | (0xfff << 10) | (destination << 5) | result
        return f'0x{base:08x}u, 0x{add:08x}u'
    if kinds in ARCH_PATTERNS:
        width = (variant & 1) << 31
        if kinds[-2] == 'CMPI':
            cmp = 0x7100001f | width | ((variant >> 1) << 22) | (0xfff << 10) | (3 << 5)
        else:
            cmp = 0x6b00001f | width | ((3 if variant & 1 else 4) << 16) | (3 << 5)
        offset = (-0x40000, -1, 0, 0x3ffff)[variant] & 0x7ffff
        branch = 0x54000000 | (offset << 5) | (0, 1, 10, 13)[variant]
        prefix = ''
        if kinds[0] == 'MUL':
            # Vary producer/consumer aliases and both W/X width combinations.
            mul = FIXTURE_BASE['MUL'] | ((variant >> 1) << 31) | (4 << 16) | (3 << 5) | (3, 4, 5, 3)[variant]
            prefix = f'0x{mul:08x}u, '
        return prefix + f'0x{cmp:08x}u, 0x{branch:08x}u'
    words = []
    for i, kind in enumerate(kinds):
        width64 = variant in (0, 3) or (variant == 2 and (fold or i % 2 == 0))
        word = FIXTURE_BASE[kind] | (int(width64) << 31)
        # Cover independent operands, rd=rn=rm, and producer/consumer chains.
        rd = 30 if fold or variant == 1 else 3 + i
        rn = 30 if variant == 1 else 2 + i if variant >= 2 else 15 + i
        rm = rn if variant == 1 else 3
        if kind in ('MOVZ', 'MOVK'):
            lane = (0 if variant == 3 else i) % (4 if width64 else 2)
            word |= (lane << 21) | ((0xffff - i * 0x102) << 5)
        elif kind in ('LSRI', 'ASRI'):
            size = 64 if width64 else 32
            shift = (0, size - 1, 3, size // 2)[variant]
            word |= (int(width64) << 22) | (shift << 16) | ((size - 1) << 10) | (rn << 5)
        elif kind == 'MOV':
            word |= rm << 16
        elif kind == 'ADD_LSL':
            word |= ((1, 31, 3, 5)[variant] << 10) | (rn << 5) | (rm << 16)
        elif kind == 'SUB_ASR':
            shift = (0, 31, 3, 5)[variant]
            word |= (shift << 10) | (rn << 5) | (rm << 16)
        elif kind in ('ADDI', 'SUBI'):
            word |= (rn << 5) | (0xfff << 10) | ((i % 2) << 22)
        else:
            word |= (rn << 5) | (rm << 16)
        words.append(word | rd)
    return ', '.join(f'0x{word:08x}u' for word in words)


def emit_fixtures(patterns):
    rows = ['/* Generated by scripts/ace/generate.py. */',
            'static const struct {',
            '    uint16_t token;', '    uint8_t length;', '    uint32_t words[4];',
            '} ace_fixtures[] = {']
    for token, fold, kinds in patterns:
        for variant in range(4):
            words = fixture_words(kinds, fold, variant)
            rows.append(f'    {{{token}, {len(kinds)}, {{{words}}}}},')
    rows.append('};')
    (HERE / 'fixtures.inc').write_text('\n'.join(rows) + '\n')


def emit():
    patterns = read_patterns()
    emit_fixtures(patterns)
    version = hashlib.sha256()
    for path in (Path(__file__), HERE / 'patterns.ace', DEST / 'ace_dictionary.h'):
        version.update(path.read_bytes())
    fingerprint = version.hexdigest()[:16]
    entries = []
    lines = [
        '/* Generated by scripts/ace/generate.py from patterns.ace. */',
        f'#define ACE_DICTIONARY_VERSION UINT64_C(0x{fingerprint})',
        f'#define ACE_TOKEN_COUNT {len(patterns)}',
        'static const ace_pattern ace_patterns[ACE_TOKEN_COUNT + 1] = {',
        '    {0, 0, 0, {0}, 0},',
    ]
    for token, const, kinds in patterns:
        ops = ', '.join(f'ACE_{kind}' for kind in kinds)
        cost = 5 + (1 if const else 2) * len(kinds)
        effects = ARCH_PATTERNS.get(kinds, '0')
        entries.append(dict(token=token, guestInstructions=len(kinds), operations=list(kinds),
                            normalizedOperands=[OPERANDS[kind] for kind in kinds],
                            guards=operand_guards(kinds, const), estimatedCost=cost,
                            readsMemory=False, writesMemory=False, constantFold=const,
                            writesNZCV='ACE_EFFECT_NZCV' in effects,
                            nextPC='conditional' if 'ACE_EFFECT_BRANCH' in effects else 'fallthrough'))
        lines.append(f'    {{{len(kinds)}, {cost}, {int(const)}, {{{ops}}}, {effects}}}, /* {token} */')
    # All tokens start with a pair. Traverse each bucket in ascending ID order
    # so equal-cost plans retain the same tie break as a full dictionary scan.
    heads = {}
    links = [0] * (len(patterns) + 1)
    for token, _, kinds in reversed(patterns):
        pair = kinds[:2]
        links[token] = heads.get(pair, 0)
        heads[pair] = token
    lines.extend(['};', '', 'static const uint8_t ace_pair_head[ACE_KIND_COUNT][ACE_KIND_COUNT] = {'])
    for (a, b), first in sorted(heads.items()):
        lines.append(f'    [ACE_{a}][ACE_{b}] = {first},')
    lines.extend(['};', '', 'static const uint8_t ace_pair_next[ACE_TOKEN_COUNT + 1] = {'])
    for i in range(0, len(links), 16):
        lines.append('    ' + ', '.join(map(str, links[i:i + 16])) + ',')
    lines.extend(['};', '', 'static inline int ace_operand_guards(uint16_t token, const ace_ir *ops) {',
                  '    switch (token) {'])
    for entry in entries:
        if entry['guards']:
            predicate = ' && '.join(entry['guards'])
            lines.append(f"    case {entry['token']}: return {predicate};")
    lines.extend(['    default: return 1;', '    }', '}', '',
                  'static inline void ace_execute(uint16_t token, const ace_ir *ops, uint64_t x[31]) {',
                  '    switch (token) {'])
    for token, const, kinds in patterns:
        if kinds in ARCH_PATTERNS:
            continue
        lines.append(f'    case {token}: {{ /* {" ".join(kinds)} */')
        if const:
            lines.append(f'        x[ops[0].rd] = ace_constant_value(ops, {len(kinds)});')
        else:
            i = 0
            while i < len(kinds):
                pair = kinds[i:i + 2]
                if pair == ('MOV', 'MOV'):
                    lines.append(f'        ace_move_pair(ops + {i}, x);')
                    i += 2
                    continue
                if len(pair) == 2 and all(kind in ('ADDI', 'SUBI') for kind in pair):
                    lines.append(f'        ace_arithmetic_pair(ops + {i}, x);')
                    i += 2
                    continue
                kind = kinds[i]
                lines.append(f'        {{ ace_ir o = ops[{i}]; x[o.rd] = ace_narrow({EXPRESSIONS[kind]}, o); }}')
                i += 1
        lines.extend(['        break;', '    }'])
    lines.extend(['    }', '}'])
    lines.extend(['', 'static inline uint64_t ace_execute_arch(uint16_t token, const ace_ir *ops,',
                  '        uint64_t x[31], uint64_t pc, uint64_t *pstate) {',
                  '    switch (token) {'])
    for token, _, kinds in patterns:
        if kinds not in ARCH_PATTERNS:
            continue
        lines.append(f'    case {token}: {{ /* {" ".join(kinds)} */')
        if kinds[0] == 'ADRP':
            lines.extend(['        uint64_t page = (pc & ~UINT64_C(0xfff)) + ace_displacement(ops[0], 21, 12);',
                          '        if (ops[0].rd != ops[1].rd) x[ops[0].rd] = page;',
                          '        x[ops[1].rd] = page + ace_immediate(ops[1]);',
                          '        return pc + 8;'])
        else:
            if kinds[0] == 'MUL':
                # Commit the result before resolving either CMP operand. Each
                # instruction independently determines the register width.
                lines.extend(['        ace_ir o = ops[0];',
                              '        x[o.rd] = ace_narrow(x[o.rn] * x[o.rm], o);',
                              '        ++ops;',
                              '        pc += 4;'])
            rhs = 'ace_immediate(ops[0])' if kinds[-2] == 'CMPI' else 'x[ops[0].rm]'
            lines.extend([f'        uint64_t flags = ace_compare_flags(ops[0], x[ops[0].rn], {rhs});',
                          '        *pstate = (*pstate & ~UINT64_C(0xf0000000)) | flags;',
                          '        return ace_condition(ops[1].rd, flags)',
                          '            ? pc + 4 + ace_displacement(ops[1], 19, 2) : pc + 8;'])
        lines.append('    }')
    lines.extend(['    default:', '        ace_execute(token, ops, x);',
                  '        return pc + 4u * ace_patterns[token].length;', '    }', '}'])
    (DEST / 'ace_dictionary_generated.inc').write_text('\n'.join(lines) + '\n')
    manifest = dict(schemaVersion=1, dictionaryVersion=fingerprint, entries=entries)
    (HERE / 'dictionary-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')


if __name__ == '__main__':
    emit()
