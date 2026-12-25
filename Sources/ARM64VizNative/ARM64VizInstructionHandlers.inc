/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Decoded-opcode handlers shared by prepared streams and the standalone APIs.
 * Register and memory semantics are defined here once. The native kernel can
 * resolve this handler before execution and retain it with its decoded block. */
typedef struct {
    AVZNativeMemoryReadCallback read_memory;
    AVZNativeMemoryWriteCallback write_memory;
    AVZNativeMemoryCanAccessCallback can_access_memory;
    AVZNativeSystemRegisterReadCallback read_system_register;
    AVZNativeSystemRegisterWriteCallback write_system_register;
    AVZNativeSystemInstructionCallback execute_system_instruction;
    AVZNativeExceptionReturnCallback exception_return;
    AVZNativeSynchronousExceptionCallback synchronous_exception;
    AVZNativeWaitCallback wait;
    int uses_fast_memory_context;
    void *memory_context;
} AVZInstructionCallbacks;

typedef int (*AVZInstructionHandler)(const AVZNativeInstruction *, AVZNativeCPU *,
                                    const AVZInstructionCallbacks *);

#define AVZ_INSTRUCTION_HANDLER(name) \
static int avz_execute_##name( \
    const AVZNativeInstruction *instruction __attribute__((unused)), \
    AVZNativeCPU *cpu, \
    const AVZInstructionCallbacks *callbacks __attribute__((unused))) { \
    const uint64_t pc __attribute__((unused)) = cpu->pc;

#define read_memory (callbacks->read_memory)
#define write_memory (callbacks->write_memory)
#define can_access_memory (callbacks->can_access_memory)
#define read_system_register (callbacks->read_system_register)
#define write_system_register (callbacks->write_system_register)
#define execute_system_instruction (callbacks->execute_system_instruction)
#define exception_return (callbacks->exception_return)
#define synchronous_exception (callbacks->synchronous_exception)
#define wait (callbacks->wait)
#define uses_fast_memory_context (callbacks->uses_fast_memory_context)
#define memory_context (callbacks->memory_context)

/* Only these instruction families consult the native-kernel atomic provider. */
#define AVZ_TRY_ATOMIC_PROVIDER() do { \
    if (cpu->atomic_instruction != NULL) \
        return cpu->atomic_instruction(cpu->atomic_instruction_context, instruction, cpu) == 1; \
} while (0)

AVZ_INSTRUCTION_HANDLER(NOP)
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(HALT)
    cpu->pc = pc + 4;
    cpu->halted = 1;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SYSTEM_REGISTER_READ)
    uint64_t value = 0;
    int use_local_system_registers =
        read_system_register == 0 ||
        read_system_register == avz_native_fast_read_system_register;
    uint16_t system_register_key = decoded_system_register_key(instruction->raw);
    switch ((use_local_system_registers || (cpu->local_el0_registers &&
        avz_native_is_local_el0_register(system_register_key))) ? system_register_key : UINT16_MAX) {
    case (3u << 14) | (0u << 11) | (4u << 7) | (2u << 3) | 2u:
        value = cpu->pstate & UINT64_C(0xc);
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (2u << 3) | 0u:
        value = cpu->pstate & UINT64_C(0xf0000000);
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (2u << 3) | 1u:
        value = cpu->pstate & UINT64_C(0x3c0);
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 0u:
        value = cpu->fpcr;
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 1u:
        value = avz_native_cpu_fpsr(cpu);
        break;
    default:
        if (read_system_register == 0 ||
            !read_system_register(
                memory_context,
                instruction->raw,
                pc,
                cpu->pstate,
                cpu->sp,
                &value
            )) {
            return 0;
        }
        break;
    }
    write_register(cpu, instruction->rt, value);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SYSTEM_REGISTER_WRITE)
    uint64_t value = read_register(cpu, instruction->rt);
    int use_local_system_registers =
        write_system_register == 0 ||
        write_system_register == avz_native_fast_write_system_register;
    uint16_t system_register_key = decoded_system_register_key(instruction->raw);
    switch ((use_local_system_registers || (cpu->local_el0_registers &&
        avz_native_is_local_el0_register(system_register_key))) ? system_register_key : UINT16_MAX) {
    case (3u << 14) | (0u << 11) | (4u << 7) | (2u << 3) | 2u:
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (2u << 3) | 0u:
        cpu->pstate =
            (cpu->pstate & ~UINT64_C(0xf0000000)) |
            (value & UINT64_C(0xf0000000));
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (2u << 3) | 1u:
        cpu->pstate =
            (cpu->pstate & ~UINT64_C(0x3c0)) |
            (value & UINT64_C(0x3c0));
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 0u:
        avz_native_cpu_write_fpcr(cpu, value);
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 1u:
        avz_native_cpu_write_fpsr(cpu, value);
        break;
    default:
        if (write_system_register == 0 ||
            !write_system_register(
                memory_context,
                instruction->raw,
                pc,
                value,
                &cpu->pstate,
                &cpu->sp
            )) {
            return 0;
        }
        break;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(BARRIER)
    atomic_thread_fence(memory_order_seq_cst);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(CLEAR_EXCLUSIVE)
    AVZ_TRY_ATOMIC_PROVIDER();
    clear_exclusive_reservation(cpu);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SYSTEM_INSTRUCTION)
    if (execute_system_instruction == 0 ||
        !execute_system_instruction(
            memory_context,
            instruction->raw,
            read_register(cpu, instruction->rt)
        )) {
        return 0;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(EXCEPTION_RETURN)
    return exception_return != 0 &&
        exception_return(memory_context, &cpu->pstate, &cpu->sp, &cpu->pc);
}

AVZ_INSTRUCTION_HANDLER(PSTATE_IMMEDIATE)
    if (instruction->flags == 0x6) {
        cpu->pstate |= (uint64_t)instruction->immediate;
    } else {
        cpu->pstate &= ~(uint64_t)instruction->immediate;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SYNCHRONOUS_EXCEPTION)
    if (synchronous_exception == 0 ||
        !synchronous_exception(
            memory_context,
            instruction->raw,
            cpu->x,
            &cpu->pstate,
            &cpu->sp,
            &cpu->pc
        )) {
        return 0;
    }
    clear_exclusive_reservation(cpu);
    return 1;
}

AVZ_INSTRUCTION_HANDLER(WAIT)
    return wait != 0 ? wait(memory_context, instruction->raw, &cpu->pc) : 0;
}

AVZ_INSTRUCTION_HANDLER(ADR)
    uint64_t base = (instruction->flags & 1) ? (pc & ~UINT64_C(0xfff)) : pc;
    write_register(
        cpu,
        instruction->rd,
        add_signed_offset(base, instruction->immediate)
    );
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(CBZ)
    uint64_t value = instruction->bits == 64
        ? read_register(cpu, instruction->rt)
        : (read_register(cpu, instruction->rt) & UINT64_C(0xffffffff));
    int branch_non_zero = (instruction->flags & 1) != 0;
    cpu->pc = ((value != 0) == branch_non_zero)
        ? add_signed_offset(pc, instruction->immediate)
        : pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(TBZ)
    int bit_set = ((read_register(cpu, instruction->rt) >> instruction->shift_amount) & 1) != 0;
    int branch_non_zero = (instruction->flags & 1) != 0;
    cpu->pc = (bit_set == branch_non_zero)
        ? add_signed_offset(pc, instruction->immediate)
        : pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(BCOND)
    cpu->pc = condition_holds(instruction->condition, cpu->pstate)
        ? add_signed_offset(pc, instruction->immediate)
        : pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(CONDITIONAL_COMPARE_REGISTER)
    unsigned bits = instruction->bits;
    uint64_t flags;
    if (condition_holds(instruction->condition, cpu->pstate)) {
        uint64_t lhs = masked_operand(read_register(cpu, instruction->rn), bits);
        uint64_t rhs = masked_operand(read_register(cpu, instruction->rm), bits);
        uint64_t result = 0;
        if ((instruction->flags & 1) != 0) {
            rhs = (~rhs) & mask_for_bits(bits);
        }
        flags = add_with_carry_nzcv(lhs, rhs, (instruction->flags & 1) != 0, bits, &result);
    } else {
        flags = (uint64_t)instruction->immediate;
    }
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(CONDITIONAL_COMPARE_IMMEDIATE)
    unsigned bits = instruction->bits;
    uint64_t flags;
    if (condition_holds(instruction->condition, cpu->pstate)) {
        uint64_t lhs = masked_operand(read_register(cpu, instruction->rn), bits);
        uint64_t rhs = masked_operand((uint64_t)instruction->immediate, bits);
        uint64_t result = 0;
        if ((instruction->flags & 1) != 0) {
            rhs = (~rhs) & mask_for_bits(bits);
        }
        flags = add_with_carry_nzcv(lhs, rhs, (instruction->flags & 1) != 0, bits, &result);
    } else {
        flags = (uint64_t)instruction->immediate2;
    }
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(ADD_SUB_IMMEDIATE)
    unsigned bits = instruction->bits;
    int subtract = (instruction->flags & 1) != 0;
    int set_flags = (instruction->flags & 2) != 0;
    uint64_t lhs = masked_operand(read_base_register(cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand((uint64_t)instruction->immediate, bits);
    uint64_t result;
    if (subtract) {
        rhs = (~rhs) & mask_for_bits(bits);
    }
    uint64_t flags = add_with_carry_nzcv(lhs, rhs, subtract ? 1 : 0, bits, &result);
    if (set_flags) {
        cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
        write_register(cpu, instruction->rd, result);
    } else {
        write_base_register(cpu, instruction->rd, result);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(MOVE_WIDE)
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t imm = (uint64_t)instruction->immediate;
    uint64_t value;
    switch (instruction->flags) {
    case 0:
        value = (~imm) & mask;
        break;
    case 2:
        value = imm & mask;
        break;
    case 3: {
        uint64_t field_mask = (UINT64_C(0xffff) << instruction->shift_amount) & mask;
        value = (read_register(cpu, instruction->rd) & ~field_mask) | (imm & field_mask);
        value &= mask;
        break;
    }
    default:
        return 0;
    }
    write_register(cpu, instruction->rd, value);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(ADD_SUB_SHIFTED_REGISTER)
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_register(cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand(read_register(cpu, instruction->rm), bits);
    uint64_t result;
    switch (instruction->shift_type) {
    case 0:
        rhs = (rhs << instruction->shift_amount) & mask;
        break;
    case 1:
        rhs >>= instruction->shift_amount;
        break;
    case 2:
        if (instruction->shift_amount > 0) {
            if (bits == 64) {
                rhs = (uint64_t)(((int64_t)rhs) >> instruction->shift_amount);
            } else {
                rhs = (uint64_t)(((int32_t)(uint32_t)rhs) >> instruction->shift_amount);
            }
        }
        rhs &= mask;
        break;
    default:
        return 0;
    }
    int subtract = (instruction->flags & 1) != 0;
    int set_flags = (instruction->flags & 2) != 0;
    if (subtract) {
        rhs = (~rhs) & mask;
    }
    uint64_t flags = add_with_carry_nzcv(lhs, rhs, subtract ? 1 : 0, bits, &result);
    if (set_flags) {
        cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
    }
    write_register(cpu, instruction->rd, result);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(ADD_SUB_CARRY)
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_register(cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand(read_register(cpu, instruction->rm), bits);
    uint64_t result;
    int subtract = (instruction->flags & 1) != 0;
    int set_flags = (instruction->flags & 2) != 0;
    int carry_in = (cpu->pstate & UINT64_C(0x20000000)) != 0;
    if (subtract) {
        rhs = (~rhs) & mask;
    }
    uint64_t flags = add_with_carry_nzcv(lhs, rhs, carry_in, bits, &result);
    if (set_flags) {
        cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
    }
    write_register(cpu, instruction->rd, result);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(ADD_SUB_EXTENDED_REGISTER)
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_base_register(cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand(
        extended_register_value(read_register(cpu, instruction->rm), instruction->condition)
            << instruction->shift_amount,
        bits
    );
    uint64_t result;
    int subtract = (instruction->flags & 1) != 0;
    int set_flags = (instruction->flags & 2) != 0;
    if (subtract) {
        rhs = (~rhs) & mask;
    }
    uint64_t flags = add_with_carry_nzcv(lhs, rhs, subtract ? 1 : 0, bits, &result);
    if (set_flags) {
        cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
        write_register(cpu, instruction->rd, result);
    } else {
        write_base_register(cpu, instruction->rd, result);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOGICAL_SHIFTED_REGISTER)
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_register(cpu, instruction->rn), bits);
    uint64_t rhs = shifted_register_value(
        read_register(cpu, instruction->rm),
        instruction->shift_type,
        instruction->shift_amount,
        bits
    );
    uint8_t opcode = instruction->flags & 3;
    if ((instruction->flags & 4) != 0) {
        rhs = (~rhs) & mask;
    }

    uint64_t result;
    switch (opcode) {
    case 0:
        result = lhs & rhs;
        break;
    case 1:
        result = lhs | rhs;
        break;
    case 2:
        result = lhs ^ rhs;
        break;
    case 3:
        result = lhs & rhs;
        cpu->pstate &= ~UINT64_C(0xf0000000);
        if ((result & sign_bit_for_bits(bits)) != 0) {
            cpu->pstate |= UINT64_C(0x80000000);
        }
        if (result == 0) {
            cpu->pstate |= UINT64_C(0x40000000);
        }
        break;
    default:
        return 0;
    }

    write_register(cpu, instruction->rd, result & mask);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(EXTRACT_REGISTER)
    unsigned bits = instruction->bits;
    unsigned lsb = instruction->shift_amount;
    uint64_t mask = mask_for_bits(bits);
    uint64_t low = masked_operand(read_register(cpu, instruction->rm), bits);
    uint64_t high = masked_operand(read_register(cpu, instruction->rn), bits);
    uint64_t result = lsb == 0
        ? low
        : ((high << (bits - lsb)) | (low >> lsb)) & mask;
    write_register(cpu, instruction->rd, result);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOGICAL_IMMEDIATE)
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_register(cpu, instruction->rn), bits);
    uint64_t immediate = ((uint64_t)instruction->immediate) & mask;
    uint8_t opcode = instruction->flags & 3;
    uint64_t result;
    switch (opcode) {
    case 0:
        result = lhs & immediate;
        break;
    case 1:
        result = lhs | immediate;
        break;
    case 2:
        result = lhs ^ immediate;
        break;
    case 3:
        result = lhs & immediate;
        cpu->pstate &= ~UINT64_C(0xf0000000);
        if ((result & sign_bit_for_bits(bits)) != 0) {
            cpu->pstate |= UINT64_C(0x80000000);
        }
        if (result == 0) {
            cpu->pstate |= UINT64_C(0x40000000);
        }
        break;
    default:
        return 0;
    }
    if (opcode == 3) {
        write_register(cpu, instruction->rd, result & mask);
    } else {
        write_base_register(cpu, instruction->rd, result & mask);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(REGISTER_BRANCH)
    uint64_t target = read_register(cpu, instruction->rn);
    if ((instruction->flags & 1) != 0) {
        cpu->x[30] = pc + 4;
    }
    cpu->pc = target;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(CONDITIONAL_SELECT)
    unsigned bits = instruction->bits;
    uint64_t value;
    uint8_t operation = instruction->flags & 3;
    int invert_or_negate = (instruction->flags & 4) != 0;

    if (condition_holds(instruction->condition, cpu->pstate)) {
        value = read_register(cpu, instruction->rn);
    } else {
        uint64_t fallback = read_register(cpu, instruction->rm);
        if (operation == 0) {
            value = invert_or_negate ? ~fallback : fallback;
        } else if (operation == 1) {
            value = invert_or_negate ? (UINT64_C(0) - fallback) : (fallback + 1);
        } else {
            return 0;
        }
    }

    write_register(cpu, instruction->rd, masked_operand(value, bits));
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(BITFIELD_MOVE)
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint8_t opcode = instruction->flags & 3;
    uint8_t immr = instruction->shift_amount;
    uint8_t imms = instruction->condition;
    uint64_t source = masked_operand(read_register(cpu, instruction->rn), bits);
    uint64_t rotated = rotate_right_width(source, immr, bits);
    uint64_t write_mask = ((uint64_t)instruction->immediate) & mask;
    uint64_t top_mask = ((uint64_t)instruction->immediate2) & mask;
    uint64_t result;

    switch (opcode) {
    case 0: {
        uint64_t partial = (rotated & write_mask) & top_mask;
        uint64_t sign_bit = (source >> (imms & (bits - 1))) & 1;
        uint64_t sign_fill = sign_bit ? mask : 0;
        result = (sign_fill & ~top_mask) | partial;
        break;
    }
    case 1: {
        uint64_t insert_value = 0;
        uint64_t insert_mask = 0;
        bitfield_insert(source, immr, imms, bits, &insert_value, &insert_mask);
        result = (read_register(cpu, instruction->rd) & ~insert_mask & mask) |
            (insert_value & insert_mask);
        break;
    }
    case 2:
        result = (rotated & write_mask) & top_mask;
        break;
    default:
        return 0;
    }

    write_register(cpu, instruction->rd, result & mask);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(DATA_PROCESSING_ONE_SOURCE)
    unsigned bits = instruction->bits;
    uint64_t source = masked_operand(read_register(cpu, instruction->rn), bits);
    uint64_t result;

    switch (instruction->flags) {
    case 0x00:
        result = reverse_bits_width(source, bits);
        break;
    case 0x01:
        result = reverse_bytes_group(source, 2, bits);
        break;
    case 0x02:
        result = reverse_bytes_group(source, 4, bits);
        break;
    case 0x03:
        if (bits != 64) {
            return 0;
        }
        result = reverse_bytes_group(source, 8, bits);
        break;
    case 0x04:
        result = count_leading_zeros_width(source, bits);
        break;
    case 0x05:
        result = count_leading_sign_bits_width(source, bits);
        break;
    default:
        return 0;
    }

    write_register(cpu, instruction->rd, result);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(DATA_PROCESSING_TWO_SOURCE)
    unsigned bits = instruction->bits;
    uint64_t source = read_register(cpu, instruction->rn);
    uint64_t rhs = read_register(cpu, instruction->rm);
    uint64_t result;

    switch (instruction->flags) {
    case 0x02:
        source = masked_operand(source, bits);
        rhs = masked_operand(rhs, bits);
        result = rhs == 0 ? 0 : source / rhs;
        break;
    case 0x03:
        result = signed_divide_width(source, rhs, bits);
        break;
    case 0x08:
        result = shifted_register_value(source, 0, (uint8_t)(rhs & (bits - 1u)), bits);
        break;
    case 0x09:
        result = shifted_register_value(source, 1, (uint8_t)(rhs & (bits - 1u)), bits);
        break;
    case 0x0a:
        result = shifted_register_value(source, 2, (uint8_t)(rhs & (bits - 1u)), bits);
        break;
    case 0x0b:
        result = rotate_right_width(source, (unsigned)(rhs & (bits - 1u)), bits);
        break;
    case 0x10 ... 0x17: {
        unsigned byte_count = 1u << (instruction->flags & 3u);
        uint32_t polynomial = instruction->flags >= 0x14
            ? UINT32_C(0x82f63b78)
            : UINT32_C(0xedb88320);
        result = crc32_update((uint32_t)source, rhs, byte_count, polynomial);
        bits = 32;
        break;
    }
    default:
        return 0;
    }

    write_register(cpu, instruction->rd, masked_operand(result, bits));
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOAD_LITERAL)
    if (instruction->flags == 3) {
        cpu->pc = pc + 4;
        return 1;
    }
    uint64_t address = add_signed_offset(pc, instruction->immediate);
    uint64_t value = 0;
    if (!avz_native_dispatch_memory_read(
            read_memory, uses_fast_memory_context, memory_context,
            address, instruction->width, &value)) {
        return 0;
    }
    if (instruction->flags == 2) {
        value = sign_extend_loaded(value, 32);
    }
    write_register(cpu, instruction->rt, value);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_FP_LOAD_LITERAL)
    uint64_t address = add_signed_offset(pc, instruction->immediate);
    AVZNativeVectorRegister value;
    if (!read_simd_fp_register_memory(
            read_memory, uses_fast_memory_context, memory_context,
            address, instruction->width, &value)) {
        return 0;
    }
    cpu->v[instruction->rt] = value;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(MULTIPLY_ADD_SUBTRACT)
    unsigned bits = instruction->bits;
    uint64_t lhs = masked_operand(read_register(cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand(read_register(cpu, instruction->rm), bits);
    uint64_t addend = masked_operand(read_register(cpu, instruction->rt), bits);
    uint64_t product = (lhs * rhs) & mask_for_bits(bits);
    uint64_t result = (instruction->flags & 1) != 0
        ? (addend - product)
        : (addend + product);
    write_register(cpu, instruction->rd, masked_operand(result, bits));
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIGNED_MULTIPLY_LONG_ADD_SUBTRACT)
    int64_t lhs = (int64_t)(int32_t)(uint32_t)read_register(cpu, instruction->rn);
    int64_t rhs = (int64_t)(int32_t)(uint32_t)read_register(cpu, instruction->rm);
    uint64_t addend = read_register(cpu, instruction->rt);
    uint64_t product = (uint64_t)(lhs * rhs);
    uint64_t result = (instruction->flags & 1) != 0
        ? (addend - product)
        : (addend + product);
    write_register(cpu, instruction->rd, result);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(UNSIGNED_MULTIPLY_LONG_ADD_SUBTRACT)
    uint64_t lhs = read_register(cpu, instruction->rn) & UINT64_C(0xffffffff);
    uint64_t rhs = read_register(cpu, instruction->rm) & UINT64_C(0xffffffff);
    uint64_t addend = read_register(cpu, instruction->rt);
    uint64_t product = lhs * rhs;
    uint64_t result = (instruction->flags & 1) != 0
        ? (addend - product)
        : (addend + product);
    write_register(cpu, instruction->rd, result);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIGNED_MULTIPLY_HIGH)
    int64_t lhs = (int64_t)read_register(cpu, instruction->rn);
    int64_t rhs = (int64_t)read_register(cpu, instruction->rm);
    __int128 product = (__int128)lhs * (__int128)rhs;
    write_register(cpu, instruction->rd, (uint64_t)(product >> 64));
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(UNSIGNED_MULTIPLY_HIGH)
    uint64_t lhs = read_register(cpu, instruction->rn);
    uint64_t rhs = read_register(cpu, instruction->rm);
    unsigned __int128 product = (unsigned __int128)lhs * (unsigned __int128)rhs;
    write_register(cpu, instruction->rd, (uint64_t)(product >> 64));
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(BRANCH)
    if ((instruction->flags & 1) != 0) {
        cpu->x[30] = pc + 4;
    }
    cpu->pc = add_signed_offset(pc, instruction->immediate);
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOAD_STORE_UNSIGNED_IMMEDIATE)
    uint64_t address = read_base_register(cpu, instruction->rn) +
        (uint64_t)instruction->immediate;
    uint64_t value = 0;
    if ((instruction->flags & 1u) != 0u) {
        if (!avz_native_dispatch_memory_read(
                read_memory, uses_fast_memory_context, memory_context,
                address, instruction->width, &value)) {
            return 0;
        }
        if ((instruction->flags & 2u) != 0u) {
            value = sign_extend_loaded(value, instruction->bits);
            if ((instruction->flags & 4u) != 0u) {
                value &= UINT64_C(0xffffffff);
            }
        }
        write_register(cpu, instruction->rt, value);
    } else {
        value = read_register(cpu, instruction->rt) &
            mask_for_bits(instruction->bits);
        if (!avz_native_dispatch_memory_write(
                write_memory, uses_fast_memory_context, memory_context,
                address, instruction->width, value)) {
            return 0;
        }
        clear_exclusive_reservation(cpu);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOAD_ACQUIRE_STORE_RELEASE)
    uint64_t address = read_base_register(cpu, instruction->rn);
    uint64_t value = 0;
    if ((instruction->flags & 1) != 0) {
        if (!avz_native_dispatch_memory_read(
                read_memory, uses_fast_memory_context, memory_context,
                address, instruction->width, &value)) {
            return 0;
        }
        atomic_thread_fence(memory_order_acquire);
        write_register(cpu, instruction->rt, value);
    } else {
        atomic_thread_fence(memory_order_release);
        if (!avz_native_dispatch_memory_write(
                write_memory, uses_fast_memory_context, memory_context,
                address, instruction->width,
                read_register(cpu, instruction->rt) &
                    mask_for_bits(instruction->bits))) {
            return 0;
        }
        clear_exclusive_reservation(cpu);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_MOVE_VECTOR_ELEMENT_TO_GENERAL)
    write_register(
        cpu,
        instruction->rd,
        vector_element_to_general(cpu, instruction)
    );
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_GENERAL_MOVE)
    switch (instruction->flags) {
    case 0:
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){read_register(cpu, instruction->rn) & UINT64_C(0xffffffff), 0};
        break;
    case 1:
        write_register(cpu, instruction->rd, cpu->v[instruction->rn].low & UINT64_C(0xffffffff));
        break;
    case 2:
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){read_register(cpu, instruction->rn), 0};
        break;
    case 3:
        write_register(cpu, instruction->rd, cpu->v[instruction->rn].low);
        break;
    case 4:
        cpu->v[instruction->rd].high = read_register(cpu, instruction->rn);
        break;
    case 5:
        write_register(cpu, instruction->rd, cpu->v[instruction->rn].high);
        break;
    default:
        return 0;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_REGISTER_MOVE)
    if ((instruction->flags & 1) != 0) {
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){cpu->v[instruction->rn].low, 0};
    } else {
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){cpu->v[instruction->rn].low & UINT64_C(0xffffffff), 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_CONVERT_PRECISION)
    if (instruction->flags == 3u) {
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){
            (uint64_t)fp32_to_fp16_bits((uint32_t)cpu->v[instruction->rn].low),
            0
        };
    } else if (instruction->flags == 2u) {
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){
            (uint64_t)fp16_to_fp32_bits((uint16_t)cpu->v[instruction->rn].low),
            0
        };
    } else if ((instruction->flags & 1u) != 0) {
        union { uint32_t bits; float value; } source = {
            (uint32_t)cpu->v[instruction->rn].low
        };
        union { double value; uint64_t bits; } result = {
            (double)source.value
        };
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){result.bits, 0};
    } else {
        union { uint64_t bits; double value; } source = {
            cpu->v[instruction->rn].low
        };
        union { float value; uint32_t bits; } result = {
            (float)source.value
        };
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)result.bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_FP_CONVERT_NARROW_WIDEN)
    AVZNativeVectorRegister source = cpu->v[instruction->rn];
    unsigned use_upper_half = (instruction->flags >> 1) & 1u;
    if ((instruction->flags & 8u) != 0u) {
        uint16_t result0 = fp32_to_fp16_bits((uint32_t)source.low);
        uint16_t result1 = fp32_to_fp16_bits((uint32_t)(source.low >> 32));
        uint16_t result2 = fp32_to_fp16_bits((uint32_t)source.high);
        uint16_t result3 = fp32_to_fp16_bits((uint32_t)(source.high >> 32));
        uint64_t packed = (uint64_t)result0 |
            ((uint64_t)result1 << 16) |
            ((uint64_t)result2 << 32) |
            ((uint64_t)result3 << 48);
        if (use_upper_half != 0u) {
            cpu->v[instruction->rd].high = packed;
        } else {
            cpu->v[instruction->rd] = (AVZNativeVectorRegister){packed, 0};
        }
    } else if ((instruction->flags & 4u) != 0u) {
        uint64_t packed = use_upper_half != 0u ? source.high : source.low;
        uint32_t result0 = fp16_to_fp32_bits((uint16_t)packed);
        uint32_t result1 = fp16_to_fp32_bits((uint16_t)(packed >> 16));
        uint32_t result2 = fp16_to_fp32_bits((uint16_t)(packed >> 32));
        uint32_t result3 = fp16_to_fp32_bits((uint16_t)(packed >> 48));
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){
            (uint64_t)result0 | ((uint64_t)result1 << 32),
            (uint64_t)result2 | ((uint64_t)result3 << 32)
        };
    } else if ((instruction->flags & 1u) == 0u) {
        union { uint64_t bits; double value; } source0 = {source.low};
        union { uint64_t bits; double value; } source1 = {source.high};
        union { float value; uint32_t bits; } result0 = {(float)source0.value};
        union { float value; uint32_t bits; } result1 = {(float)source1.value};
        uint64_t packed = (uint64_t)result0.bits | ((uint64_t)result1.bits << 32);
        if (use_upper_half != 0u) {
            cpu->v[instruction->rd].high = packed;
        } else {
            cpu->v[instruction->rd] = (AVZNativeVectorRegister){packed, 0};
        }
    } else {
        uint64_t packed = use_upper_half != 0u ? source.high : source.low;
        union { uint32_t bits; float value; } source0 = {(uint32_t)packed};
        union { uint32_t bits; float value; } source1 = {(uint32_t)(packed >> 32)};
        union { double value; uint64_t bits; } result0 = {(double)source0.value};
        union { double value; uint64_t bits; } result1 = {(double)source1.value};
        cpu->v[instruction->rd] =
            (AVZNativeVectorRegister){result0.bits, result1.bits};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_IMMEDIATE_MOVE)
    if ((instruction->flags & 1) != 0) {
        uint64_t bits = expand_fp_immediate_bits((uint32_t)instruction->immediate, 64);
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){bits, 0};
    } else {
        uint64_t bits = expand_fp_immediate_bits((uint32_t)instruction->immediate, 32);
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_INTEGER_TO_SCALAR_FP)
    int source64 = (instruction->flags & 2) != 0;
    int destination_double = (instruction->flags & 1) != 0;
    int is_unsigned = (instruction->flags & 4) != 0;
    uint64_t source = read_register(cpu, instruction->rn);
    if (destination_double) {
        union { double value; uint64_t bits; } converted;
        if (is_unsigned) {
            converted.value = source64 ? (double)source : (double)(uint32_t)source;
        } else {
            converted.value = source64 ? (double)(int64_t)source : (double)(int32_t)(uint32_t)source;
        }
        if (instruction->shift_amount != 0) {
            converted.value = ldexp(converted.value, -(int)instruction->shift_amount);
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){converted.bits, 0};
    } else {
        union { float value; uint32_t bits; } converted;
        if (is_unsigned) {
            converted.value = source64 ? (float)source : (float)(uint32_t)source;
        } else {
            converted.value = source64 ? (float)(int64_t)source : (float)(int32_t)(uint32_t)source;
        }
        if (instruction->shift_amount != 0) {
            converted.value = ldexpf(converted.value, -(int)instruction->shift_amount);
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)converted.bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

/* Guest code can read FPSR after any instruction. Speculating the other
 * arithmetic alternatives can set flags unrelated to the selected opcode. */
#if defined(__clang__) && defined(__aarch64__)
#pragma STDC FENV_ACCESS ON
#endif
AVZ_INSTRUCTION_HANDLER(FP_SCALAR_ARITHMETIC)
    int is_double = (instruction->flags & 4) != 0;
    uint8_t operation = instruction->flags & 3u;
    if ((instruction->flags & 8u) != 0u) {
        unsigned element_bits = is_double ? 64u : 32u;
        unsigned vector_bits = (instruction->flags & 16u) != 0u ? 128u : 64u;
        int by_element = (instruction->flags & 32u) != 0u;
        int pairwise = (instruction->flags & 64u) != 0u;
        uint64_t selected_rhs_bits = by_element
            ? read_vector_element(
                cpu,
                instruction->rm,
                instruction->condition,
                element_bits
            )
            : 0u;
        AVZNativeVectorRegister vector_result = {0, 0};
        for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
            unsigned pairs_per_source = vector_bits / element_bits / 2u;
            unsigned source = pairwise && lane >= pairs_per_source
                ? instruction->rm : instruction->rn;
            unsigned source_lane = pairwise ? (lane % pairs_per_source) * 2u : lane;
            uint64_t lhs_bits = read_vector_element(cpu, source, source_lane, element_bits);
            uint64_t rhs_bits = pairwise
                ? read_vector_element(cpu, source, source_lane + 1u, element_bits)
                : by_element
                ? selected_rhs_bits
                : read_vector_element(cpu, instruction->rm, lane, element_bits);
            uint64_t result_bits;
            if (is_double) {
                union { uint64_t bits; double value; } lhs = {lhs_bits};
                union { uint64_t bits; double value; } rhs = {rhs_bits};
                union { double value; uint64_t bits; } value;
                value.value = operation == 0u ? lhs.value + rhs.value
                    : operation == 1u ? lhs.value - rhs.value
                    : operation == 2u ? lhs.value * rhs.value
                    : lhs.value / rhs.value;
                result_bits = value.bits;
            } else {
                union { uint32_t bits; float value; } lhs = {(uint32_t)lhs_bits};
                union { uint32_t bits; float value; } rhs = {(uint32_t)rhs_bits};
                union { float value; uint32_t bits; } value;
                value.value = operation == 0u ? lhs.value + rhs.value
                    : operation == 1u ? lhs.value - rhs.value
                    : operation == 2u ? lhs.value * rhs.value
                    : lhs.value / rhs.value;
                result_bits = value.bits;
            }
            write_vector_element(&vector_result, lane, element_bits, result_bits);
        }
        cpu->v[instruction->rd] = vector_result;
        cpu->pc = pc + 4;
        return 1;
    }
    uint64_t scalar_rhs_bits = (instruction->flags & 32u) != 0u
        ? read_vector_element(cpu, instruction->rm, instruction->condition,
                              is_double ? 64u : 32u)
        : cpu->v[instruction->rm].low;
    if (is_double) {
        union { uint64_t bits; double value; } lhs = {cpu->v[instruction->rn].low};
        union { uint64_t bits; double value; } rhs = {scalar_rhs_bits};
        union { double value; uint64_t bits; } result;
        if (operation == 0) {
            result.value = lhs.value + rhs.value;
        } else if (operation == 1) {
            result.value = lhs.value - rhs.value;
        } else if (operation == 2) {
            result.value = lhs.value * rhs.value;
        } else if (operation == 3) {
            result.value = lhs.value / rhs.value;
        } else {
            return 0;
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){result.bits, 0};
    } else {
        union { uint32_t bits; float value; } lhs = {(uint32_t)cpu->v[instruction->rn].low};
        union { uint32_t bits; float value; } rhs = {(uint32_t)scalar_rhs_bits};
        union { float value; uint32_t bits; } result;
        if (operation == 0) {
            result.value = lhs.value + rhs.value;
        } else if (operation == 1) {
            result.value = lhs.value - rhs.value;
        } else if (operation == 2) {
            result.value = lhs.value * rhs.value;
        } else if (operation == 3) {
            result.value = lhs.value / rhs.value;
        } else {
            return 0;
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)result.bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

#if defined(__clang__) && defined(__aarch64__)
#pragma STDC FENV_ACCESS OFF
#endif

AVZ_INSTRUCTION_HANDLER(SIMD_INTEGER_MINMAX)
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1u) != 0u ? 128u : 64u;
    int is_unsigned = (instruction->flags & 2u) != 0u;
    int select_minimum = (instruction->flags & 4u) != 0u;
    AVZNativeVectorRegister vector_result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t lhs = read_vector_element(cpu, instruction->rn, lane, element_bits);
        uint64_t rhs = read_vector_element(cpu, instruction->rm, lane, element_bits);
        int select_lhs;
        if (is_unsigned) {
            select_lhs = select_minimum ? lhs < rhs : lhs > rhs;
        } else {
            int64_t signed_lhs = (int64_t)sign_extend_vector_element(
                cpu, instruction->rn, lane, element_bits
            );
            int64_t signed_rhs = (int64_t)sign_extend_vector_element(
                cpu, instruction->rm, lane, element_bits
            );
            select_lhs = select_minimum ? signed_lhs < signed_rhs : signed_lhs > signed_rhs;
        }
        write_vector_element(
            &vector_result, lane, element_bits, select_lhs ? lhs : rhs
        );
    }
    cpu->v[instruction->rd] = vector_result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_MINMAX)
    uint8_t operation = instruction->flags & 3u;
    int is_double = (instruction->flags & 4u) != 0;
    int numeric = operation < 2u;
    int minimum = (operation & 1u) != 0;
    if ((instruction->flags & 8u) != 0u) {
        unsigned element_bits = is_double ? 64u : 32u;
        unsigned vector_bits = (instruction->flags & 16u) != 0u ? 128u : 64u;
        AVZNativeVectorRegister vector_result = {0, 0};
        for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
            uint64_t lhs_bits = read_vector_element(
                cpu, instruction->rn, lane, element_bits
            );
            uint64_t rhs_bits = read_vector_element(
                cpu, instruction->rm, lane, element_bits
            );
            uint64_t result_bits;
            if (is_double) {
                union { uint64_t bits; double value; } lhs = {lhs_bits};
                union { uint64_t bits; double value; } rhs = {rhs_bits};
                union { double value; uint64_t bits; } result;
                if (!numeric && (isnan(lhs.value) || isnan(rhs.value))) {
                    result.value = NAN;
                } else {
                    result.value = minimum
                        ? fmin(lhs.value, rhs.value)
                        : fmax(lhs.value, rhs.value);
                }
                result_bits = result.bits;
            } else {
                union { uint32_t bits; float value; } lhs = {(uint32_t)lhs_bits};
                union { uint32_t bits; float value; } rhs = {(uint32_t)rhs_bits};
                union { float value; uint32_t bits; } result;
                if (!numeric && (isnan(lhs.value) || isnan(rhs.value))) {
                    result.value = NAN;
                } else {
                    result.value = minimum
                        ? fminf(lhs.value, rhs.value)
                        : fmaxf(lhs.value, rhs.value);
                }
                result_bits = result.bits;
            }
            write_vector_element(
                &vector_result, lane, element_bits, result_bits
            );
        }
        cpu->v[instruction->rd] = vector_result;
        cpu->pc = pc + 4;
        return 1;
    }
    if (is_double) {
        union { uint64_t bits; double value; } lhs = {cpu->v[instruction->rn].low};
        union { uint64_t bits; double value; } rhs = {cpu->v[instruction->rm].low};
        union { double value; uint64_t bits; } result;
        if (!numeric && (isnan(lhs.value) || isnan(rhs.value))) {
            result.value = NAN;
        } else {
            result.value = minimum ? fmin(lhs.value, rhs.value) : fmax(lhs.value, rhs.value);
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){result.bits, 0};
    } else {
        union { uint32_t bits; float value; } lhs = {(uint32_t)cpu->v[instruction->rn].low};
        union { uint32_t bits; float value; } rhs = {(uint32_t)cpu->v[instruction->rm].low};
        union { float value; uint32_t bits; } result;
        if (!numeric && (isnan(lhs.value) || isnan(rhs.value))) {
            result.value = NAN;
        } else {
            result.value = minimum ? fminf(lhs.value, rhs.value) : fmaxf(lhs.value, rhs.value);
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)result.bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_NEGATED_MULTIPLY)
    int is_double = (instruction->flags & 1u) != 0;
    if (is_double) {
        union { uint64_t bits; double value; } lhs = {cpu->v[instruction->rn].low};
        union { uint64_t bits; double value; } rhs = {cpu->v[instruction->rm].low};
        union { double value; uint64_t bits; } result = {-(lhs.value * rhs.value)};
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){result.bits, 0};
    } else {
        union { uint32_t bits; float value; } lhs = {(uint32_t)cpu->v[instruction->rn].low};
        union { uint32_t bits; float value; } rhs = {(uint32_t)cpu->v[instruction->rm].low};
        union { float value; uint32_t bits; } result = {-(lhs.value * rhs.value)};
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)result.bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_FUSED_MULTIPLY_ADD)
    int subtract_product = (instruction->flags & 1u) != 0;
    int negate_result = (instruction->flags & 2u) != 0;
    int is_double = (instruction->flags & 4u) != 0;
    if ((instruction->flags & 8u) != 0u) {
        unsigned element_bits = is_double ? 64u : 32u;
        unsigned vector_bits = (instruction->flags & 16u) != 0u ? 128u : 64u;
        int selected_element = (instruction->flags & 32u) != 0u;
        AVZNativeVectorRegister vector_result = {0, 0};
#if defined(__aarch64__) && defined(__ARM_NEON)
        if (is_double) {
            float64x2_t addend;
            float64x2_t lhs;
            float64x2_t rhs;
            memcpy(&addend, &cpu->v[instruction->rd], sizeof(addend));
            memcpy(&lhs, &cpu->v[instruction->rn], sizeof(lhs));
            if (selected_element) {
                uint64_t rhs_bits = read_vector_element(
                    cpu, instruction->rm, instruction->condition, 64u
                );
                double rhs_scalar;
                memcpy(&rhs_scalar, &rhs_bits, sizeof(rhs_scalar));
                rhs = vdupq_n_f64(rhs_scalar);
            } else {
                memcpy(&rhs, &cpu->v[instruction->rm], sizeof(rhs));
            }
            float64x2_t result = subtract_product
                ? vfmsq_f64(addend, lhs, rhs)
                : vfmaq_f64(addend, lhs, rhs);
            memcpy(&vector_result, &result, sizeof(result));
        } else if (vector_bits == 128u) {
            float32x4_t addend;
            float32x4_t lhs;
            float32x4_t rhs;
            memcpy(&addend, &cpu->v[instruction->rd], sizeof(addend));
            memcpy(&lhs, &cpu->v[instruction->rn], sizeof(lhs));
            if (selected_element) {
                uint32_t rhs_bits = (uint32_t)read_vector_element(
                    cpu, instruction->rm, instruction->condition, 32u
                );
                float rhs_scalar;
                memcpy(&rhs_scalar, &rhs_bits, sizeof(rhs_scalar));
                rhs = vdupq_n_f32(rhs_scalar);
            } else {
                memcpy(&rhs, &cpu->v[instruction->rm], sizeof(rhs));
            }
            float32x4_t result = subtract_product
                ? vfmsq_f32(addend, lhs, rhs)
                : vfmaq_f32(addend, lhs, rhs);
            memcpy(&vector_result, &result, sizeof(result));
        } else {
            float32x2_t addend;
            float32x2_t lhs;
            float32x2_t rhs;
            memcpy(&addend, &cpu->v[instruction->rd].low, sizeof(addend));
            memcpy(&lhs, &cpu->v[instruction->rn].low, sizeof(lhs));
            if (selected_element) {
                uint32_t rhs_bits = (uint32_t)read_vector_element(
                    cpu, instruction->rm, instruction->condition, 32u
                );
                float rhs_scalar;
                memcpy(&rhs_scalar, &rhs_bits, sizeof(rhs_scalar));
                rhs = vdup_n_f32(rhs_scalar);
            } else {
                memcpy(&rhs, &cpu->v[instruction->rm].low, sizeof(rhs));
            }
            float32x2_t result = subtract_product
                ? vfms_f32(addend, lhs, rhs)
                : vfma_f32(addend, lhs, rhs);
            memcpy(&vector_result.low, &result, sizeof(result));
        }
        cpu->v[instruction->rd] = vector_result;
        cpu->pc = pc + 4;
        return 1;
#endif
        for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
            unsigned source_lane = selected_element ? instruction->condition : lane;
            uint64_t lhs_bits = read_vector_element(
                cpu, instruction->rn, lane, element_bits
            );
            uint64_t rhs_bits = read_vector_element(
                cpu, instruction->rm, source_lane, element_bits
            );
            uint64_t addend_bits = read_vector_element(
                cpu, instruction->rd, lane, element_bits
            );
            uint64_t result_bits;
            if (is_double) {
                union { uint64_t bits; double value; } lhs = {lhs_bits};
                union { uint64_t bits; double value; } rhs = {rhs_bits};
                union { uint64_t bits; double value; } addend = {addend_bits};
                union { double value; uint64_t bits; } value;
                value.value = subtract_product
                    ? fma(-lhs.value, rhs.value, addend.value)
                    : fma(lhs.value, rhs.value, addend.value);
                result_bits = value.bits;
            } else {
                union { uint32_t bits; float value; } lhs = {(uint32_t)lhs_bits};
                union { uint32_t bits; float value; } rhs = {(uint32_t)rhs_bits};
                union { uint32_t bits; float value; } addend = {(uint32_t)addend_bits};
                union { float value; uint32_t bits; } value;
                value.value = subtract_product
                    ? fmaf(-lhs.value, rhs.value, addend.value)
                    : fmaf(lhs.value, rhs.value, addend.value);
                result_bits = value.bits;
            }
            write_vector_element(&vector_result, lane, element_bits, result_bits);
        }
        cpu->v[instruction->rd] = vector_result;
        cpu->pc = pc + 4;
        return 1;
    }
    if (is_double) {
        union { uint64_t bits; double value; } lhs = {cpu->v[instruction->rn].low};
        union { uint64_t bits; double value; } rhs = {
            (instruction->flags & 32u) != 0u
                ? read_vector_element(cpu, instruction->rm, instruction->condition, 64u)
                : cpu->v[instruction->rm].low
        };
        union { uint64_t bits; double value; } addend = {cpu->v[instruction->rt].low};
        union { double value; uint64_t bits; } result;
        result.value = fma(
            subtract_product ? -lhs.value : lhs.value,
            rhs.value,
            addend.value
        );
        if (negate_result) {
            result.value = -result.value;
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){result.bits, 0};
    } else {
        union { uint32_t bits; float value; } lhs = {(uint32_t)cpu->v[instruction->rn].low};
        union { uint32_t bits; float value; } rhs = {
            (uint32_t)((instruction->flags & 32u) != 0u
                ? read_vector_element(cpu, instruction->rm, instruction->condition, 32u)
                : cpu->v[instruction->rm].low)
        };
        union { uint32_t bits; float value; } addend = {(uint32_t)cpu->v[instruction->rt].low};
        union { float value; uint32_t bits; } result;
        result.value = fmaf(
            subtract_product ? -lhs.value : lhs.value,
            rhs.value,
            addend.value
        );
        if (negate_result) {
            result.value = -result.value;
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)result.bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_UNARY)
    uint8_t operation = instruction->flags & 3u;
    int is_double = (instruction->flags & 4u) != 0;
    if ((instruction->flags & 8u) != 0u) {
        unsigned element_bits = is_double ? 64u : 32u;
        unsigned vector_bits = (instruction->flags & 16u) != 0u ? 128u : 64u;
        AVZNativeVectorRegister vector_result = {0, 0};
#if defined(__aarch64__) && defined(__ARM_NEON)
        if (is_double) {
            float64x2_t source;
            float64x2_t result;
            memcpy(&source, &cpu->v[instruction->rn], sizeof(source));
            result = operation == 0u ? vabsq_f64(source)
                : operation == 1u ? vnegq_f64(source) : vsqrtq_f64(source);
            memcpy(&vector_result, &result, sizeof(result));
        } else if (vector_bits == 128u) {
            float32x4_t source;
            float32x4_t result;
            memcpy(&source, &cpu->v[instruction->rn], sizeof(source));
            result = operation == 0u ? vabsq_f32(source)
                : operation == 1u ? vnegq_f32(source) : vsqrtq_f32(source);
            memcpy(&vector_result, &result, sizeof(result));
        } else {
            float32x2_t source;
            float32x2_t result;
            memcpy(&source, &cpu->v[instruction->rn].low, sizeof(source));
            result = operation == 0u ? vabs_f32(source)
                : operation == 1u ? vneg_f32(source) : vsqrt_f32(source);
            memcpy(&vector_result.low, &result, sizeof(result));
        }
        cpu->v[instruction->rd] = vector_result;
        cpu->pc = pc + 4;
        return 1;
#endif
        for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
            uint64_t source_bits = read_vector_element(
                cpu, instruction->rn, lane, element_bits
            );
            uint64_t result_bits;
            if (operation == 0u) {
                result_bits = source_bits & ~sign_bit_for_bits(element_bits);
            } else if (operation == 1u) {
                result_bits = source_bits ^ sign_bit_for_bits(element_bits);
            } else if (is_double) {
                union { uint64_t bits; double value; } source = {source_bits};
                union { double value; uint64_t bits; } result = {sqrt(source.value)};
                result_bits = result.bits;
            } else {
                union { uint32_t bits; float value; } source = {(uint32_t)source_bits};
                union { float value; uint32_t bits; } result = {sqrtf(source.value)};
                result_bits = result.bits;
            }
            write_vector_element(&vector_result, lane, element_bits, result_bits);
        }
        cpu->v[instruction->rd] = vector_result;
        cpu->pc = pc + 4;
        return 1;
    }
    if (is_double) {
        union { uint64_t bits; double value; } source = {cpu->v[instruction->rn].low};
        union { double value; uint64_t bits; } result;
        if (operation == 0) {
            result.value = fabs(source.value);
        } else if (operation == 1) {
            result.value = -source.value;
        } else if (operation == 2) {
            result.value = sqrt(source.value);
        } else {
            return 0;
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){result.bits, 0};
    } else {
        union { uint32_t bits; float value; } source = {(uint32_t)cpu->v[instruction->rn].low};
        union { float value; uint32_t bits; } result;
        if (operation == 0) {
            result.value = fabsf(source.value);
        } else if (operation == 1) {
            result.value = -source.value;
        } else if (operation == 2) {
            result.value = sqrtf(source.value);
        } else {
            return 0;
        }
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)result.bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_RECIPROCAL_ESTIMATE)
    int reciprocal_square_root = (instruction->flags & 1u) != 0u;
    int is_double = (instruction->flags & 2u) != 0u;
    int is_vector = (instruction->flags & 4u) != 0u;
    int is_q = (instruction->flags & 8u) != 0u;
    AVZNativeVectorRegister result = {0, 0};
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (is_double) {
        if (is_vector) {
            float64x2_t source;
            float64x2_t estimate;
            memcpy(&source, &cpu->v[instruction->rn], sizeof(source));
            estimate = reciprocal_square_root
                ? vrsqrteq_f64(source)
                : vrecpeq_f64(source);
            memcpy(&result, &estimate, sizeof(result));
        } else {
            float64x1_t source;
            float64x1_t estimate;
            memcpy(&source, &cpu->v[instruction->rn].low, sizeof(source));
            estimate = reciprocal_square_root
                ? vrsqrte_f64(source)
                : vrecpe_f64(source);
            memcpy(&result.low, &estimate, sizeof(estimate));
        }
    } else if (is_vector && is_q) {
        float32x4_t source;
        float32x4_t estimate;
        memcpy(&source, &cpu->v[instruction->rn], sizeof(source));
        estimate = reciprocal_square_root
            ? vrsqrteq_f32(source)
            : vrecpeq_f32(source);
        memcpy(&result, &estimate, sizeof(result));
    } else {
        float32x2_t source;
        float32x2_t estimate;
        memcpy(&source, &cpu->v[instruction->rn].low, sizeof(source));
        estimate = reciprocal_square_root
            ? vrsqrte_f32(source)
            : vrecpe_f32(source);
        memcpy(&result.low, &estimate, sizeof(estimate));
        if (!is_vector) {
            result.low &= UINT64_C(0xffffffff);
        }
    }
#else
    unsigned element_bits = is_double ? 64u : 32u;
    unsigned lane_count = is_vector ? ((is_q ? 128u : 64u) / element_bits) : 1u;
    for (unsigned lane = 0; lane < lane_count; lane++) {
        uint64_t source_bits = read_vector_element(
            cpu, instruction->rn, lane, element_bits
        );
        uint64_t result_bits;
        if (is_double) {
            union { uint64_t bits; double value; } source = {source_bits};
            union { double value; uint64_t bits; } estimate;
            estimate.value = reciprocal_square_root
                ? 1.0 / sqrt(source.value)
                : 1.0 / source.value;
            result_bits = estimate.bits;
        } else {
            union { uint32_t bits; float value; } source = {(uint32_t)source_bits};
            union { float value; uint32_t bits; } estimate;
            estimate.value = reciprocal_square_root
                ? 1.0f / sqrtf(source.value)
                : 1.0f / source.value;
            result_bits = estimate.bits;
        }
        write_vector_element(&result, lane, element_bits, result_bits);
    }
#endif
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_RECIPROCAL_STEP)
    int reciprocal_square_root = (instruction->flags & 1u) != 0u;
    int is_double = (instruction->flags & 2u) != 0u;
    int is_vector = (instruction->flags & 4u) != 0u;
    int is_q = (instruction->flags & 8u) != 0u;
    AVZNativeVectorRegister result = {0, 0};
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (is_double) {
        if (is_vector) {
            float64x2_t lhs;
            float64x2_t rhs;
            float64x2_t step;
            memcpy(&lhs, &cpu->v[instruction->rn], sizeof(lhs));
            memcpy(&rhs, &cpu->v[instruction->rm], sizeof(rhs));
            step = reciprocal_square_root
                ? vrsqrtsq_f64(lhs, rhs)
                : vrecpsq_f64(lhs, rhs);
            memcpy(&result, &step, sizeof(result));
        } else {
            float64x1_t lhs;
            float64x1_t rhs;
            float64x1_t step;
            memcpy(&lhs, &cpu->v[instruction->rn].low, sizeof(lhs));
            memcpy(&rhs, &cpu->v[instruction->rm].low, sizeof(rhs));
            step = reciprocal_square_root
                ? vrsqrts_f64(lhs, rhs)
                : vrecps_f64(lhs, rhs);
            memcpy(&result.low, &step, sizeof(step));
        }
    } else if (is_vector && is_q) {
        float32x4_t lhs;
        float32x4_t rhs;
        float32x4_t step;
        memcpy(&lhs, &cpu->v[instruction->rn], sizeof(lhs));
        memcpy(&rhs, &cpu->v[instruction->rm], sizeof(rhs));
        step = reciprocal_square_root
            ? vrsqrtsq_f32(lhs, rhs)
            : vrecpsq_f32(lhs, rhs);
        memcpy(&result, &step, sizeof(result));
    } else {
        float32x2_t lhs;
        float32x2_t rhs;
        float32x2_t step;
        memcpy(&lhs, &cpu->v[instruction->rn].low, sizeof(lhs));
        memcpy(&rhs, &cpu->v[instruction->rm].low, sizeof(rhs));
        step = reciprocal_square_root
            ? vrsqrts_f32(lhs, rhs)
            : vrecps_f32(lhs, rhs);
        memcpy(&result.low, &step, sizeof(step));
        if (!is_vector) {
            result.low &= UINT64_C(0xffffffff);
        }
    }
#else
    unsigned element_bits = is_double ? 64u : 32u;
    unsigned lane_count = is_vector ? ((is_q ? 128u : 64u) / element_bits) : 1u;
    for (unsigned lane = 0; lane < lane_count; lane++) {
        uint64_t lhs_bits = read_vector_element(cpu, instruction->rn, lane, element_bits);
        uint64_t rhs_bits = read_vector_element(cpu, instruction->rm, lane, element_bits);
        uint64_t result_bits;
        if (is_double) {
            union { uint64_t bits; double value; } lhs = {lhs_bits};
            union { uint64_t bits; double value; } rhs = {rhs_bits};
            union { double value; uint64_t bits; } step;
            step.value = reciprocal_square_root
                ? fma(-lhs.value, rhs.value, 3.0) * 0.5
                : fma(-lhs.value, rhs.value, 2.0);
            result_bits = step.bits;
        } else {
            union { uint32_t bits; float value; } lhs = {(uint32_t)lhs_bits};
            union { uint32_t bits; float value; } rhs = {(uint32_t)rhs_bits};
            union { float value; uint32_t bits; } step;
            step.value = reciprocal_square_root
                ? fmaf(-lhs.value, rhs.value, 3.0f) * 0.5f
                : fmaf(-lhs.value, rhs.value, 2.0f);
            result_bits = step.bits;
        }
        write_vector_element(&result, lane, element_bits, result_bits);
    }
#endif
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_ROUND_INTEGRAL)
    unsigned rounding_mode = instruction->flags & 7u;
    int is_double = (instruction->flags & 8u) != 0;
    if (rounding_mode == 5) {
        static const unsigned fpcr_rounding_modes[4] = {1, 2, 3, 0};
        rounding_mode = fpcr_rounding_modes[(cpu->fpcr >> 22) & 3u];
    }
    if ((instruction->flags & 16u) != 0u) {
        unsigned element_bits = is_double ? 64u : 32u;
        unsigned vector_bits = (instruction->flags & 32u) != 0u ? 128u : 64u;
        AVZNativeVectorRegister vector_result = {0, 0};
        for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
            uint64_t source_bits = read_vector_element(
                cpu, instruction->rn, lane, element_bits
            );
            uint64_t result_bits;
            if (is_double) {
                union { uint64_t bits; double value; } source = {source_bits};
                union { double value; uint64_t bits; } result;
                result.value = isfinite(source.value)
                    ? round_fp_to_integral(source.value, rounding_mode)
                    : source.value;
                result_bits = result.bits;
            } else {
                union { uint32_t bits; float value; } source = {(uint32_t)source_bits};
                union { float value; uint32_t bits; } result;
                result.value = isfinite(source.value)
                    ? (float)round_fp_to_integral((double)source.value, rounding_mode)
                    : source.value;
                result_bits = result.bits;
            }
            write_vector_element(&vector_result, lane, element_bits, result_bits);
        }
        cpu->v[instruction->rd] = vector_result;
        cpu->pc = pc + 4;
        return 1;
    }
    if (is_double) {
        union { uint64_t bits; double value; } source = {cpu->v[instruction->rn].low};
        if (!isfinite(source.value)) {
            cpu->v[instruction->rd] = (AVZNativeVectorRegister){source.bits, 0};
        } else {
            union { double value; uint64_t bits; } result = {
                round_fp_to_integral(source.value, rounding_mode)
            };
            cpu->v[instruction->rd] = (AVZNativeVectorRegister){result.bits, 0};
        }
    } else {
        union { uint32_t bits; float value; } source = {(uint32_t)cpu->v[instruction->rn].low};
        if (!isfinite(source.value)) {
            cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)source.bits, 0};
        } else {
            union { float value; uint32_t bits; } result = {
                (float)round_fp_to_integral((double)source.value, rounding_mode)
            };
            cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)result.bits, 0};
        }
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SCALAR_FP_ABSOLUTE_DIFFERENCE)
    int is_double = (instruction->flags & 1u) != 0;
    unsigned element_bits = is_double ? 64u : 32u;
    unsigned lanes = (instruction->flags & 2u) != 0u
        ? ((instruction->flags & 4u) != 0u ? 128u : 64u) / element_bits : 1u;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < lanes; lane++) {
        uint64_t lhs_bits = read_vector_element(cpu, instruction->rn, lane, element_bits);
        uint64_t rhs_bits = read_vector_element(cpu, instruction->rm, lane, element_bits);
        uint64_t result_bits;
        if (is_double) {
            union { uint64_t bits; double value; } lhs = {lhs_bits};
            union { uint64_t bits; double value; } rhs = {rhs_bits};
            union { double value; uint64_t bits; } value = {fabs(lhs.value - rhs.value)};
            result_bits = value.bits;
        } else {
            union { uint32_t bits; float value; } lhs = {(uint32_t)lhs_bits};
            union { uint32_t bits; float value; } rhs = {(uint32_t)rhs_bits};
            union { float value; uint32_t bits; } value = {fabsf(lhs.value - rhs.value)};
            result_bits = value.bits;
        }
        write_vector_element(&result, lane, element_bits, result_bits);
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_FP_IMMEDIATE_MOVE)
    cpu->v[instruction->rd] = duplicate_simd_element(
        (uint64_t)instruction->immediate,
        instruction->bits,
        (instruction->flags & 1u) != 0
    );
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_CONDITIONAL_SELECT)
    int is_double = (instruction->flags & 1) != 0;
    AVZNativeVectorRegister source = condition_holds(instruction->condition, cpu->pstate)
        ? cpu->v[instruction->rn]
        : cpu->v[instruction->rm];
    cpu->v[instruction->rd] = is_double
        ? (AVZNativeVectorRegister){source.low, 0}
        : (AVZNativeVectorRegister){source.low & UINT64_C(0xffffffff), 0};
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_CONDITIONAL_COMPARE)
    uint64_t flags;
    if (condition_holds(instruction->condition, cpu->pstate)) {
        if ((instruction->flags & 1u) != 0) {
            union { uint64_t bits; double value; } lhs = {cpu->v[instruction->rn].low};
            union { uint64_t bits; double value; } rhs = {cpu->v[instruction->rm].low};
            flags = fp_compare_nzcv_double(lhs.value, rhs.value);
        } else {
            union { uint32_t bits; float value; } lhs = {(uint32_t)cpu->v[instruction->rn].low};
            union { uint32_t bits; float value; } rhs = {(uint32_t)cpu->v[instruction->rm].low};
            flags = fp_compare_nzcv_float(lhs.value, rhs.value);
        }
    } else {
        flags = ((uint64_t)instruction->immediate & UINT64_C(0xf)) << 28;
    }
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | flags;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_COMPARE)
    int is_double = (instruction->flags & 1) != 0;
    int compare_zero = (instruction->flags & 2) != 0;
    uint64_t flags;
    if (is_double) {
        union { uint64_t bits; double value; } lhs = {cpu->v[instruction->rn].low};
        union { uint64_t bits; double value; } rhs = {compare_zero ? 0 : cpu->v[instruction->rm].low};
        flags = fp_compare_nzcv_double(lhs.value, rhs.value);
    } else {
        union { uint32_t bits; float value; } lhs = {(uint32_t)cpu->v[instruction->rn].low};
        union { uint32_t bits; float value; } rhs = {compare_zero ? 0 : (uint32_t)cpu->v[instruction->rm].low};
        flags = fp_compare_nzcv_float(lhs.value, rhs.value);
    }
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(FP_SCALAR_CONVERT_TO_INTEGER)
    int is_double = (instruction->flags & 1) != 0;
    int is_unsigned = (instruction->flags & 4) != 0;
    int vector_destination = (instruction->flags & 8) != 0;
    unsigned bits = instruction->bits == 0 ? 64 : instruction->bits;
    double value;
    if (is_double) {
        union { uint64_t bits; double value; } source = {cpu->v[instruction->rn].low};
        value = source.value;
    } else {
        union { uint32_t bits; float value; } source = {(uint32_t)cpu->v[instruction->rn].low};
        value = (double)source.value;
    }
    if (instruction->shift_amount != 0u) {
        value = ldexp(value, instruction->shift_amount);
    }
    value = round_fp_to_integral(value, (instruction->flags >> 4) & 7u);
    uint64_t converted = is_unsigned
        ? unsigned_integer_bits_from_fp(value, bits)
        : signed_integer_bits_from_fp(value, bits);
    if (bits == 32) {
        converted &= UINT64_C(0xffffffff);
    }
    if (vector_destination) {
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){converted, 0};
    } else {
        write_register(cpu, instruction->rd, converted);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_FP_CONVERT_TO_INTEGER)
    int is_double = (instruction->flags & 1u) != 0u;
    int is_unsigned = (instruction->flags & 2u) != 0u;
    int is_q = (instruction->flags & 4u) != 0u;
    unsigned rounding_mode = (instruction->flags >> 3) & 7u;
    AVZNativeVectorRegister result = {0, 0};
    if (instruction->shift_amount != 0u) {
        unsigned element_bits = is_double ? 64u : 32u;
        unsigned vector_bits = is_q ? 128u : 64u;
        for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
            uint64_t source_bits = read_vector_element(
                cpu, instruction->rn, lane, element_bits
            );
            double value;
            if (is_double) {
                union { uint64_t bits; double value; } source = {source_bits};
                value = source.value;
            } else {
                union { uint32_t bits; float value; } source = {(uint32_t)source_bits};
                value = (double)source.value;
            }
            value = trunc(ldexp(value, instruction->shift_amount));
            uint64_t converted = is_unsigned
                ? unsigned_integer_bits_from_fp(value, element_bits)
                : signed_integer_bits_from_fp(value, element_bits);
            write_vector_element(&result, lane, element_bits, converted);
        }
        cpu->v[instruction->rd] = result;
        cpu->pc = pc + 4;
        return 1;
    }
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (is_double) {
        float64x2_t source;
        memcpy(&source, &cpu->v[instruction->rn], sizeof(source));
        if (is_unsigned) {
            uint64x2_t converted;
            switch (rounding_mode) {
            case 1: converted = vcvtnq_u64_f64(source); break;
            case 2: converted = vcvtpq_u64_f64(source); break;
            case 3: converted = vcvtmq_u64_f64(source); break;
            case 4: converted = vcvtaq_u64_f64(source); break;
            default: converted = vcvtq_u64_f64(source); break;
            }
            memcpy(&result, &converted, sizeof(result));
        } else {
            int64x2_t converted;
            switch (rounding_mode) {
            case 1: converted = vcvtnq_s64_f64(source); break;
            case 2: converted = vcvtpq_s64_f64(source); break;
            case 3: converted = vcvtmq_s64_f64(source); break;
            case 4: converted = vcvtaq_s64_f64(source); break;
            default: converted = vcvtq_s64_f64(source); break;
            }
            memcpy(&result, &converted, sizeof(result));
        }
    } else if (is_q) {
        float32x4_t source;
        memcpy(&source, &cpu->v[instruction->rn], sizeof(source));
        if (is_unsigned) {
            uint32x4_t converted;
            switch (rounding_mode) {
            case 1: converted = vcvtnq_u32_f32(source); break;
            case 2: converted = vcvtpq_u32_f32(source); break;
            case 3: converted = vcvtmq_u32_f32(source); break;
            case 4: converted = vcvtaq_u32_f32(source); break;
            default: converted = vcvtq_u32_f32(source); break;
            }
            memcpy(&result, &converted, sizeof(result));
        } else {
            int32x4_t converted;
            switch (rounding_mode) {
            case 1: converted = vcvtnq_s32_f32(source); break;
            case 2: converted = vcvtpq_s32_f32(source); break;
            case 3: converted = vcvtmq_s32_f32(source); break;
            case 4: converted = vcvtaq_s32_f32(source); break;
            default: converted = vcvtq_s32_f32(source); break;
            }
            memcpy(&result, &converted, sizeof(result));
        }
    } else {
        float32x2_t source;
        memcpy(&source, &cpu->v[instruction->rn].low, sizeof(source));
        if (is_unsigned) {
            uint32x2_t converted;
            switch (rounding_mode) {
            case 1: converted = vcvtn_u32_f32(source); break;
            case 2: converted = vcvtp_u32_f32(source); break;
            case 3: converted = vcvtm_u32_f32(source); break;
            case 4: converted = vcvta_u32_f32(source); break;
            default: converted = vcvt_u32_f32(source); break;
            }
            memcpy(&result.low, &converted, sizeof(converted));
        } else {
            int32x2_t converted;
            switch (rounding_mode) {
            case 1: converted = vcvtn_s32_f32(source); break;
            case 2: converted = vcvtp_s32_f32(source); break;
            case 3: converted = vcvtm_s32_f32(source); break;
            case 4: converted = vcvta_s32_f32(source); break;
            default: converted = vcvt_s32_f32(source); break;
            }
            memcpy(&result.low, &converted, sizeof(converted));
        }
    }
#else
    unsigned element_bits = is_double ? 64u : 32u;
    unsigned vector_bits = is_q ? 128u : 64u;
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t source_bits = read_vector_element(
            cpu, instruction->rn, lane, element_bits
        );
        double value;
        if (is_double) {
            union { uint64_t bits; double value; } source = {source_bits};
            value = source.value;
        } else {
            union { uint32_t bits; float value; } source = {(uint32_t)source_bits};
            value = (double)source.value;
        }
        value = round_fp_to_integral(value, rounding_mode);
        uint64_t converted = is_unsigned
            ? unsigned_integer_bits_from_fp(value, element_bits)
            : signed_integer_bits_from_fp(value, element_bits);
        write_vector_element(&result, lane, element_bits, converted);
    }
#endif
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SCALAR_SIGNED_INTEGER_TO_FP)
    int is_unsigned = (instruction->flags & 2) != 0;
    if ((instruction->flags & 4u) != 0u) {
        unsigned element_bits = (instruction->flags & 1u) != 0u ? 64u : 32u;
        unsigned vector_bits = (instruction->flags & 8u) != 0u ? 128u : 64u;
        AVZNativeVectorRegister converted_vector = {0, 0};
        for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
            uint64_t source = read_vector_element(cpu, instruction->rn, lane, element_bits);
            uint64_t converted_bits;
            if (element_bits == 64u) {
                union { double value; uint64_t bits; } converted;
                converted.value = is_unsigned ? (double)source : (double)(int64_t)source;
                converted_bits = converted.bits;
            } else {
                union { float value; uint32_t bits; } converted;
                converted.value = is_unsigned
                    ? (float)(uint32_t)source
                    : (float)(int32_t)(uint32_t)source;
                converted_bits = converted.bits;
            }
            write_vector_element(&converted_vector, lane, element_bits, converted_bits);
        }
        cpu->v[instruction->rd] = converted_vector;
        cpu->pc = pc + 4;
        return 1;
    }
    if ((instruction->flags & 1) != 0) {
        union { double value; uint64_t bits; } converted;
        converted.value = is_unsigned
            ? (double)cpu->v[instruction->rn].low
            : (double)(int64_t)cpu->v[instruction->rn].low;
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){converted.bits, 0};
    } else {
        union { float value; uint32_t bits; } converted;
        converted.value = is_unsigned
            ? (float)(uint32_t)cpu->v[instruction->rn].low
            : (float)(int32_t)(uint32_t)cpu->v[instruction->rn].low;
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){(uint64_t)converted.bits, 0};
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_INSERT_GENERAL_TO_ELEMENT)
    AVZNativeVectorRegister vector = cpu->v[instruction->rd];
    write_vector_element(
        &vector,
        instruction->condition,
        instruction->bits,
        read_register(cpu, instruction->rn)
    );
    cpu->v[instruction->rd] = vector;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_INSERT_VECTOR_ELEMENT)
    uint64_t value = read_vector_element(
        cpu,
        instruction->rn,
        instruction->shift_amount,
        instruction->bits
    );
    AVZNativeVectorRegister vector = cpu->v[instruction->rd];
    write_vector_element(
        &vector,
        instruction->condition,
        instruction->bits,
        value
    );
    cpu->v[instruction->rd] = vector;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SIGNED_SHIFT_LONG_S_TO_D)
    unsigned shift = instruction->shift_amount;
    unsigned source_lane_base = instruction->condition;
    unsigned source_bits = instruction->bits != 0 ? instruction->bits : 32u;
    unsigned destination_bits = source_bits * 2u;
    unsigned destination_lane_count = 128u / destination_bits;
    AVZNativeVectorRegister result = {0, 0};

    if (!(source_bits == 8u || source_bits == 16u || source_bits == 32u) ||
        shift > source_bits) {
        return 0;
    }

    for (unsigned lane = 0; lane < destination_lane_count; lane++) {
        uint64_t source = (instruction->flags & 1u) != 0u
            ? read_vector_element(
                cpu, instruction->rn, source_lane_base + lane, source_bits
            )
            : sign_extend_vector_element(
                cpu, instruction->rn, source_lane_base + lane, source_bits
            );
        uint64_t value = source << shift;
        write_vector_element(&result, lane, destination_bits, value);
    }

    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_TABLE_LOOKUP)
    unsigned lane_count = (instruction->flags & 1) != 0 ? 16u : 8u;
    unsigned table_register_count = instruction->condition;
    unsigned table_byte_count = table_register_count * 16u;
    int preserve_destination = (instruction->flags & 2) != 0;
    AVZNativeVectorRegister result = {0, 0};
    if (preserve_destination) {
        result.low = cpu->v[instruction->rd].low;
        result.high = lane_count == 16u ? cpu->v[instruction->rd].high : 0;
    }

    for (unsigned lane = 0; lane < lane_count; lane++) {
        uint64_t index = read_vector_element(cpu, instruction->rm, lane, 8);
        uint64_t byte = 0;
        if (index < table_byte_count) {
            unsigned table_register_offset = (unsigned)(index >> 4);
            unsigned table_lane = (unsigned)(index & 0xfu);
            unsigned source_register = (instruction->rn + table_register_offset) & 0x1fu;
            byte = read_vector_element(cpu, source_register, table_lane, 8);
        } else if (preserve_destination) {
            byte = read_vector_element(cpu, instruction->rd, lane, 8);
        }
        write_vector_element(&result, lane, 8, byte);
    }

    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_EXTRACT_VECTOR)
    unsigned byte_count = (instruction->flags & 1u) != 0 ? 16u : 8u;
    unsigned byte_offset = instruction->shift_amount;
    AVZNativeVectorRegister first = cpu->v[instruction->rn];
    AVZNativeVectorRegister second = cpu->v[instruction->rm];
    AVZNativeVectorRegister result = {0, 0};

    if (byte_count == 8u) {
        if (byte_offset == 0u) {
            result.low = first.low;
        } else {
            unsigned shift = byte_offset * 8u;
            result.low = (first.low >> shift) | (second.low << (64u - shift));
        }
    } else if (byte_offset == 0u) {
        result = first;
    } else if (byte_offset < 8u) {
        unsigned shift = byte_offset * 8u;
        result.low = (first.low >> shift) | (first.high << (64u - shift));
        result.high = (first.high >> shift) | (second.low << (64u - shift));
    } else if (byte_offset == 8u) {
        result.low = first.high;
        result.high = second.low;
    } else {
        unsigned shift = (byte_offset - 8u) * 8u;
        result.low = (first.high >> shift) | (second.low << (64u - shift));
        result.high = (second.low >> shift) | (second.high << (64u - shift));
    }

    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_PERMUTE_TWO_VECTOR)
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = instruction->condition != 0 ? 128u : 64u;
    unsigned lane_count = vector_bits / element_bits;
    unsigned half_lane_count = lane_count / 2u;
    unsigned op = instruction->flags & 7u;
    unsigned operation = op & 3u;
    unsigned second_part = (op & 4u) != 0;
    AVZNativeVectorRegister result = {0, 0};

    if (lane_count < 2u || operation == 0u) {
        return 0;
    }

    for (unsigned lane = 0; lane < lane_count; lane++) {
        unsigned source_register = instruction->rn;
        unsigned source_lane = 0;
        switch (operation) {
        case 1u:
            if (lane < half_lane_count) {
                source_lane = lane * 2u + second_part;
            } else {
                source_register = instruction->rm;
                source_lane = (lane - half_lane_count) * 2u + second_part;
            }
            break;
        case 2u:
            source_register = (lane & 1u) == 0 ? instruction->rn : instruction->rm;
            source_lane = (lane / 2u) * 2u + second_part;
            break;
        case 3u:
            source_register = (lane & 1u) == 0 ? instruction->rn : instruction->rm;
            source_lane = (lane / 2u) + (second_part ? half_lane_count : 0u);
            break;
        default:
            return 0;
        }

        write_vector_element(
            &result,
            lane,
            element_bits,
            read_vector_element(cpu, source_register, source_lane, element_bits)
        );
    }

    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_ADD_VECTOR)
    unsigned element_bits = instruction->bits;
    if ((instruction->flags & (32u | 4u)) == 32u) {
        unsigned vector_bits = (instruction->flags & 1u) != 0u ? 128u : 64u;
        int is_unsigned = (instruction->flags & 64u) != 0u;
        uint64_t lane_mask = mask_for_bits(element_bits);
        AVZNativeVectorRegister result = {0, 0};
        for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
            int64_t lhs = is_unsigned
                ? (int64_t)read_vector_element(cpu, instruction->rn, lane, element_bits)
                : (int64_t)sign_extend_vector_element(cpu, instruction->rn, lane, element_bits);
            int64_t rhs = is_unsigned
                ? (int64_t)read_vector_element(cpu, instruction->rm, lane, element_bits)
                : (int64_t)sign_extend_vector_element(cpu, instruction->rm, lane, element_bits);
            /* At most 32-bit operands: their full difference fits int64_t. */
            uint64_t value = (uint64_t)(lhs >= rhs ? lhs - rhs : rhs - lhs);
            if ((instruction->flags & 128u) != 0u) {
                value += read_vector_element(cpu, instruction->rd, lane, element_bits);
            }
            write_vector_element(&result, lane, element_bits, value & lane_mask);
        }
        cpu->v[instruction->rd] = result;
        cpu->pc = pc + 4;
        return 1;
    }
    if ((instruction->flags & 4u) != 0u) {
        unsigned destination_bits = element_bits * 2u;
        unsigned lane_count = 128u / destination_bits;
        unsigned source_lane_base = (instruction->flags & 1u) != 0u
            ? 64u / element_bits
            : 0u;
        int subtract = (instruction->flags & 2u) != 0u;
        int is_unsigned = (instruction->flags & 8u) != 0u;
        int lhs_is_wide = (instruction->flags & 16u) != 0u;
        int absolute_difference = (instruction->flags & 32u) != 0u;
        int accumulates = (instruction->flags & 128u) != 0u;
        uint64_t destination_mask = mask_for_bits(destination_bits);
        AVZNativeVectorRegister result = {0, 0};

        for (unsigned lane = 0; lane < lane_count; lane++) {
            uint64_t lhs = lhs_is_wide
                ? read_vector_element(cpu, instruction->rn, lane, destination_bits)
                : (is_unsigned
                    ? read_vector_element(
                        cpu, instruction->rn, source_lane_base + lane, element_bits
                    )
                    : sign_extend_vector_element(
                        cpu, instruction->rn, source_lane_base + lane, element_bits
                    ));
            uint64_t rhs = is_unsigned
                ? read_vector_element(
                    cpu, instruction->rm, source_lane_base + lane, element_bits
                )
                : sign_extend_vector_element(
                    cpu, instruction->rm, source_lane_base + lane, element_bits
                );
            uint64_t value;
            if (absolute_difference) {
                if (is_unsigned) {
                    value = lhs >= rhs ? lhs - rhs : rhs - lhs;
                } else {
                    int64_t signed_lhs = (int64_t)lhs;
                    int64_t signed_rhs = (int64_t)rhs;
                    value = (uint64_t)(signed_lhs >= signed_rhs
                        ? signed_lhs - signed_rhs
                        : signed_rhs - signed_lhs);
                }
                if (accumulates) {
                    value += read_vector_element(
                        cpu, instruction->rd, lane, destination_bits
                    );
                }
            } else {
                value = subtract ? lhs - rhs : lhs + rhs;
            }
            write_vector_element(
                &result, lane, destination_bits, value & destination_mask
            );
        }

        cpu->v[instruction->rd] = result;
        cpu->pc = pc + 4;
        return 1;
    }
    unsigned vector_bits = (instruction->flags & 1) != 0 ? 128 : 64;
    int subtract = (instruction->flags & 2u) != 0;
    uint64_t lane_mask = mask_for_bits(element_bits);
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t lhs = read_vector_element(cpu, instruction->rn, lane, element_bits);
        uint64_t rhs = read_vector_element(cpu, instruction->rm, lane, element_bits);
        uint64_t value = subtract ? lhs - rhs : lhs + rhs;
        write_vector_element(&result, lane, element_bits, value & lane_mask);
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_UNSIGNED_SHIFT_REGISTER)
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1u) != 0 ? 128u : 64u;
    uint64_t lane_mask = mask_for_bits(element_bits);
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t value = read_vector_element(cpu, instruction->rn, lane, element_bits);
        uint64_t raw_shift = read_vector_element(cpu, instruction->rm, lane, element_bits);
        int shift = (int)(int8_t)(raw_shift & UINT64_C(0xff));
        uint64_t shifted = 0;
        if (shift >= 0) {
            shifted = (unsigned)shift < element_bits
                ? (value << (unsigned)shift) & lane_mask
                : 0;
        } else {
            unsigned magnitude = (unsigned)(-shift);
            int negative = (instruction->flags & 2u) != 0u &&
                (value & (UINT64_C(1) << (element_bits - 1u))) != 0u;
            if (magnitude >= element_bits) {
                shifted = negative ? lane_mask : 0u;
            } else {
                shifted = value >> magnitude;
                if (negative) {
                    shifted |= lane_mask ^ (lane_mask >> magnitude);
                }
            }
        }
        write_vector_element(&result, lane, element_bits, shifted);
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_INTEGER_NEGATE)
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 2u) != 0u
        ? 64u
        : ((instruction->flags & 1u) != 0u ? 128u : 64u);
    uint64_t lane_mask = mask_for_bits(element_bits);
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t source = read_vector_element(cpu, instruction->rn, lane, element_bits);
        int absolute = (instruction->flags & 4u) != 0u;
        uint64_t value = absolute && (source >> (element_bits - 1u)) == 0u
            ? source : (UINT64_C(0) - source) & lane_mask;
        write_vector_element(&result, lane, element_bits, value);
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SHIFT_LEFT_IMMEDIATE)
    if (!execute_simd_shift_left_immediate_portable(cpu, instruction)) {
        return 0;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_MULTIPLY_LONG)
    if (execute_simd_polynomial_multiply(cpu, instruction)) {
        cpu->pc = pc + 4;
        return 1;
    }
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (execute_simd_multiply_long_neon(cpu, instruction)) {
        cpu->pc = pc + 4;
        return 1;
    }
#endif
    if ((instruction->flags & 4u) != 0u) {
        unsigned element_bits = instruction->bits;
        unsigned vector_bits = (instruction->flags & 8u) != 0u ? 128u : 64u;
        unsigned lane_count = vector_bits / element_bits;
        uint64_t lane_mask = mask_for_bits(element_bits);
        unsigned operation = (instruction->flags >> 4) & 3u;
        int by_element = (instruction->flags & 64u) != 0u;
        uint64_t selected_rhs = by_element
            ? read_vector_element(
                cpu,
                instruction->rm,
                instruction->condition,
                element_bits
            )
            : 0u;
        AVZNativeVectorRegister result = {0, 0};
        for (unsigned lane = 0; lane < lane_count; lane++) {
            uint64_t lhs = read_vector_element(
                cpu, instruction->rn, lane, element_bits
            );
            uint64_t rhs = by_element
                ? selected_rhs
                : read_vector_element(cpu, instruction->rm, lane, element_bits);
            uint64_t value = (lhs * rhs) & lane_mask;
            if (operation != 0u) {
                uint64_t accumulator = read_vector_element(
                    cpu, instruction->rd, lane, element_bits
                );
                value = operation == 1u
                    ? (accumulator + value) & lane_mask
                    : (accumulator - value) & lane_mask;
            }
            write_vector_element(
                &result,
                lane,
                element_bits,
                value
            );
        }
        cpu->v[instruction->rd] = result;
        cpu->pc = pc + 4;
        return 1;
    }

    unsigned source_bits = instruction->bits;
    unsigned destination_bits = source_bits * 2u;
    unsigned source_lane_base = (instruction->flags & 1u) != 0 ? 64u / source_bits : 0u;
    unsigned destination_lanes = 128u / destination_bits;
    int is_unsigned = (instruction->flags & 2u) != 0;
    int accumulates = (instruction->flags & 8u) != 0;
    int subtracts = (instruction->flags & 16u) != 0;
    int by_element = (instruction->flags & 64u) != 0;
    uint64_t selected_rhs = by_element
        ? read_vector_element(
            cpu, instruction->rm, instruction->condition, source_bits
        )
        : 0u;
    uint64_t destination_mask = mask_for_bits(destination_bits);
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < destination_lanes; lane++) {
        unsigned source_lane = source_lane_base + lane;
        uint64_t product;
        if (is_unsigned) {
            uint64_t lhs = read_vector_element(cpu, instruction->rn, source_lane, source_bits);
            uint64_t rhs = by_element
                ? selected_rhs
                : read_vector_element(cpu, instruction->rm, source_lane, source_bits);
            product = lhs * rhs;
        } else {
            int64_t lhs = (int64_t)sign_extend_vector_element(
                cpu, instruction->rn, source_lane, source_bits
            );
            int64_t rhs = by_element
                ? sign_extend_u64(selected_rhs, source_bits)
                : (int64_t)sign_extend_vector_element(
                    cpu, instruction->rm, source_lane, source_bits
                );
            product = (uint64_t)(lhs * rhs);
        }
        if (accumulates) {
            uint64_t accumulator = read_vector_element(
                cpu, instruction->rd, lane, destination_bits
            );
            product = subtracts
                ? (accumulator - product) & destination_mask
                : (accumulator + product) & destination_mask;
        }
        write_vector_element(&result, lane, destination_bits, product);
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_NARROW_HIGH)
    if ((instruction->flags & 64u) != 0u) {
        unsigned source_bits = instruction->bits;
        unsigned destination_bits = source_bits / 2u;
        unsigned lanes = (instruction->flags & 128u) ? 1u : 128u / source_bits;
        unsigned upper = instruction->flags & 1u;
        uint64_t maximum = instruction->condition == 1u
            ? (UINT64_C(1) << (destination_bits - 1u)) - 1u
            : mask_for_bits(destination_bits);
        int64_t minimum = instruction->condition == 1u
            ? -(INT64_C(1) << (destination_bits - 1u)) : 0;
        AVZNativeVectorRegister result = upper ? cpu->v[instruction->rd]
            : (AVZNativeVectorRegister){0, 0};
        for (unsigned lane = 0; lane < lanes; lane++) {
            uint64_t value;
            int saturated = 0;
            if (instruction->condition == 2u) {
                value = read_vector_element(cpu, instruction->rn, lane, source_bits);
                if ((instruction->flags & 16u) != 0u) {
                    __uint128_t wide = value;
                    if ((instruction->flags & 8u) != 0u) {
                        wide += ((__uint128_t)1) << (instruction->shift_amount - 1u);
                    }
                    value = (uint64_t)(wide >> instruction->shift_amount);
                }
                if (value > maximum) {
                    value = maximum;
                    saturated = 1;
                }
            } else {
                int64_t source = (int64_t)sign_extend_vector_element(
                    cpu, instruction->rn, lane, source_bits);
                if ((instruction->flags & 16u) != 0u) {
                    __int128 wide = source;
                    if ((instruction->flags & 8u) != 0u) {
                        wide += ((__int128)1) << (instruction->shift_amount - 1u);
                    }
                    source = (int64_t)(wide >> instruction->shift_amount);
                }
                if (source < minimum) {
                    source = minimum;
                    saturated = 1;
                } else if (source > (int64_t)maximum) {
                    source = (int64_t)maximum;
                    saturated = 1;
                }
                value = (uint64_t)source;
            }
            if (saturated) {
                cpu->fpsr |= UINT64_C(1) << 27;
            }
            write_vector_element(&result, lane + (upper ? lanes : 0u), destination_bits, value);
        }
        cpu->v[instruction->rd] = result;
        cpu->pc = pc + 4;
        return 1;
    }
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (execute_simd_narrow_high_neon(cpu, instruction)) {
        cpu->pc = pc + 4;
        return 1;
    }
#endif
    unsigned source_bits = instruction->bits;
    unsigned destination_bits = source_bits / 2u;
    unsigned lane_count = 128u / source_bits;
    unsigned writes_upper_half = instruction->flags & 1u;
    if ((instruction->flags & 32u) != 0u) {
        AVZNativeVectorRegister result = writes_upper_half != 0u
            ? cpu->v[instruction->rd]
            : (AVZNativeVectorRegister){0, 0};
        for (unsigned lane = 0; lane < lane_count; lane++) {
            write_vector_element(
                &result,
                lane + (writes_upper_half != 0u ? lane_count : 0u),
                destination_bits,
                read_vector_element(cpu, instruction->rn, lane, source_bits)
            );
        }
        cpu->v[instruction->rd] = result;
        cpu->pc = pc + 4;
        return 1;
    }
    if ((instruction->flags & 8u) != 0) {
        uint64_t source_mask = mask_for_bits(source_bits);
        uint64_t rounding = (instruction->flags & 16u) != 0u
            ? UINT64_C(1) << (instruction->shift_amount - 1u)
            : 0u;
        AVZNativeVectorRegister result = writes_upper_half != 0
            ? cpu->v[instruction->rd]
            : (AVZNativeVectorRegister){0, 0};
        for (unsigned lane = 0; lane < lane_count; lane++) {
            uint64_t value = read_vector_element(cpu, instruction->rn, lane, source_bits);
            value = ((value + rounding) & source_mask) >> instruction->shift_amount;
            write_vector_element(
                &result,
                lane + (writes_upper_half != 0 ? lane_count : 0u),
                destination_bits,
                value
            );
        }
        cpu->v[instruction->rd] = result;
        cpu->pc = pc + 4;
        return 1;
    }
    unsigned rounds = instruction->flags & 2u;
    unsigned subtracts = instruction->flags & 4u;
    uint64_t source_mask = mask_for_bits(source_bits);
    uint64_t rounding = rounds != 0 ? UINT64_C(1) << (destination_bits - 1u) : 0;
    AVZNativeVectorRegister result = writes_upper_half != 0
        ? cpu->v[instruction->rd]
        : (AVZNativeVectorRegister){0, 0};

    for (unsigned lane = 0; lane < lane_count; lane++) {
        uint64_t lhs = read_vector_element(cpu, instruction->rn, lane, source_bits);
        uint64_t rhs = read_vector_element(cpu, instruction->rm, lane, source_bits);
        uint64_t wide_result = subtracts != 0 ? lhs - rhs : lhs + rhs;
        wide_result = (wide_result + rounding) & source_mask;
        write_vector_element(
            &result,
            lane + (writes_upper_half != 0 ? lane_count : 0u),
            destination_bits,
            wide_result >> destination_bits
        );
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_COMPARE_EQUAL_VECTOR)
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1) != 0 ? 128 : 64;
    unsigned comparison = instruction->flags >> 1;
    uint64_t lane_mask = mask_for_bits(element_bits);
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t lhs = read_vector_element(cpu, instruction->rn, lane, element_bits);
        uint64_t rhs = read_vector_element(cpu, instruction->rm, lane, element_bits);
        int matches;
        switch (comparison) {
        case 0:
            matches = lhs == rhs;
            break;
        case 1:
            matches = (lhs & rhs) != 0;
            break;
        case 2:
            matches = lhs > rhs;
            break;
        case 3:
            matches = lhs >= rhs;
            break;
        case 4:
            matches = lhs == 0;
            break;
        case 5:
            matches = (int64_t)sign_extend_vector_element(
                cpu, instruction->rn, lane, element_bits
            ) > 0;
            break;
        case 6:
            matches = (int64_t)sign_extend_vector_element(
                cpu, instruction->rn, lane, element_bits
            ) >= 0;
            break;
        case 7:
            matches = (int64_t)sign_extend_vector_element(
                cpu, instruction->rn, lane, element_bits
            ) < 0;
            break;
        case 8:
            matches = (int64_t)sign_extend_vector_element(
                cpu, instruction->rn, lane, element_bits
            ) <= 0;
            break;
        case 9:
            matches = (int64_t)sign_extend_vector_element(
                cpu, instruction->rn, lane, element_bits
            ) > (int64_t)sign_extend_vector_element(
                cpu, instruction->rm, lane, element_bits
            );
            break;
        case 10:
            matches = (int64_t)sign_extend_vector_element(
                cpu, instruction->rn, lane, element_bits
            ) >= (int64_t)sign_extend_vector_element(
                cpu, instruction->rm, lane, element_bits
            );
            break;
        default:
            return 0;
        }
        write_vector_element(&result, lane, element_bits, matches ? lane_mask : 0);
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_FP_COMPARE_VECTOR)
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1u) != 0u ? 128u : 64u;
    unsigned comparison = instruction->flags >> 1;
    uint64_t lane_mask = mask_for_bits(element_bits);
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t lhs_bits =
            read_vector_element(cpu, instruction->rn, lane, element_bits);
        uint64_t rhs_bits = comparison >= 5u
            ? 0u
            : read_vector_element(cpu, instruction->rm, lane, element_bits);
        int matches;
        if (element_bits == 32u) {
            union { uint32_t bits; float value; } lhs = {(uint32_t)lhs_bits};
            union { uint32_t bits; float value; } rhs = {(uint32_t)rhs_bits};
            switch (comparison) {
            case 0: matches = lhs.value == rhs.value; break;
            case 1: matches = lhs.value > rhs.value; break;
            case 2: matches = lhs.value >= rhs.value; break;
            case 3: matches = fabsf(lhs.value) > fabsf(rhs.value); break;
            case 4: matches = fabsf(lhs.value) >= fabsf(rhs.value); break;
            case 5: matches = lhs.value == 0.0f; break;
            case 6: matches = lhs.value > 0.0f; break;
            case 7: matches = lhs.value >= 0.0f; break;
            case 8: matches = lhs.value < 0.0f; break;
            case 9: matches = lhs.value <= 0.0f; break;
            default: return 0;
            }
        } else {
            union { uint64_t bits; double value; } lhs = {lhs_bits};
            union { uint64_t bits; double value; } rhs = {rhs_bits};
            switch (comparison) {
            case 0: matches = lhs.value == rhs.value; break;
            case 1: matches = lhs.value > rhs.value; break;
            case 2: matches = lhs.value >= rhs.value; break;
            case 3: matches = fabs(lhs.value) > fabs(rhs.value); break;
            case 4: matches = fabs(lhs.value) >= fabs(rhs.value); break;
            case 5: matches = lhs.value == 0.0; break;
            case 6: matches = lhs.value > 0.0; break;
            case 7: matches = lhs.value >= 0.0; break;
            case 8: matches = lhs.value < 0.0; break;
            case 9: matches = lhs.value <= 0.0; break;
            default: return 0;
            }
        }
        write_vector_element(
            &result,
            lane,
            element_bits,
            matches ? lane_mask : 0u
        );
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_REVERSE_ELEMENTS)
    unsigned element_bits = instruction->bits;
    unsigned container_bits = instruction->shift_amount;
    unsigned vector_bits = (instruction->flags & 1u) != 0 ? 128u : 64u;
    unsigned elements_per_container = container_bits / element_bits;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        unsigned container_start = (lane / elements_per_container) * elements_per_container;
        unsigned offset = lane % elements_per_container;
        unsigned source_lane = container_start + elements_per_container - 1u - offset;
        write_vector_element(
            &result,
            lane,
            element_bits,
            read_vector_element(cpu, instruction->rn, source_lane, element_bits)
        );
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_COUNT_SET_BITS)
    unsigned vector_bits = (instruction->flags & 1) != 0 ? 128 : 64;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / 8u; lane++) {
        uint8_t byte = (uint8_t)read_vector_element(cpu, instruction->rn, lane, 8);
        write_vector_element(&result, lane, 8, popcount_u8(byte));
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_COUNT_LEADING_ZEROS)
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1u) != 0u ? 128u : 64u;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t value = read_vector_element(
            cpu, instruction->rn, lane, element_bits
        );
        write_vector_element(
            &result, lane, element_bits,
            count_leading_zeros_width(value, element_bits)
        );
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_BITWISE_NOT)
    cpu->v[instruction->rd] = (AVZNativeVectorRegister){
        ~cpu->v[instruction->rn].low,
        (instruction->flags & 1u) != 0 ? ~cpu->v[instruction->rn].high : 0
    };
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SHA256)
    if (!execute_simd_sha256(cpu, instruction)) return 0;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_HALVING_ADD_SUBTRACT)
    if (!execute_simd_halving_add_subtract(cpu, instruction)) return 0;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SATURATING_MULTIPLY_HIGH)
    if (!execute_simd_saturating_multiply_high(cpu, instruction)) return 0;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SATURATING_ADD_SUBTRACT)
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (execute_simd_saturating_add_subtract_neon(cpu, instruction)) {
        cpu->pc = pc + 4;
        return 1;
    }
#endif
    if (!execute_simd_saturating_add_subtract_portable(cpu, instruction)) {
        return 0;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SHIFT_RIGHT_IMMEDIATE)
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (execute_simd_shift_right_immediate_neon(cpu, instruction)) {
        cpu->pc = pc + 4;
        return 1;
    }
#endif
    if (!execute_simd_shift_right_immediate_portable(cpu, instruction)) {
        return 0;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_ORR_VECTOR)
    if ((instruction->flags >> 1) > 7)
        return 0;
    cpu->v[instruction->rd] = avz_native_simd_logical_value(
        instruction->flags, cpu->v[instruction->rd],
        cpu->v[instruction->rn], cpu->v[instruction->rm]);
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_UNSIGNED_MAX_PAIRWISE)
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1u) != 0 ? 128 : 64;
    unsigned source_lanes = vector_bits / element_bits;
    unsigned half_lanes = source_lanes / 2u;
    int select_minimum = (instruction->flags & 2u) != 0;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < half_lanes; lane++) {
        uint64_t lhs0 = read_vector_element(cpu, instruction->rn, lane * 2u, element_bits);
        uint64_t lhs1 = read_vector_element(cpu, instruction->rn, lane * 2u + 1u, element_bits);
        uint64_t rhs0 = read_vector_element(cpu, instruction->rm, lane * 2u, element_bits);
        uint64_t rhs1 = read_vector_element(cpu, instruction->rm, lane * 2u + 1u, element_bits);
        uint64_t lhs = select_minimum
            ? (lhs0 < lhs1 ? lhs0 : lhs1)
            : (lhs0 > lhs1 ? lhs0 : lhs1);
        uint64_t rhs = select_minimum
            ? (rhs0 < rhs1 ? rhs0 : rhs1)
            : (rhs0 > rhs1 ? rhs0 : rhs1);
        write_vector_element(&result, lane, element_bits, lhs);
        write_vector_element(&result, half_lanes + lane, element_bits, rhs);
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_DUPLICATE_GENERAL)
    execute_simd_duplicate_general(cpu, instruction);
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_MOVI_ZERO)
    cpu->v[instruction->rd] = (AVZNativeVectorRegister){0, 0};
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_MOVI_BYTE)
    uint64_t byte = (uint64_t)instruction->immediate & UINT64_C(0xff);
    uint64_t repeated = 0;
    for (unsigned lane = 0; lane < 8; lane++) {
        repeated |= byte << (lane * 8u);
    }
    cpu->v[instruction->rd] = (AVZNativeVectorRegister){
        repeated,
        (instruction->flags & 1) != 0 ? repeated : 0
    };
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_MOVI_WORD_IMMEDIATE)
    AVZNativeVectorRegister immediate = duplicate_simd_element(
        (uint64_t)instruction->immediate,
        instruction->bits,
        (instruction->flags & 1) != 0
    );
    if ((instruction->flags & 2u) != 0u) {
        cpu->v[instruction->rd].low |= immediate.low;
        if ((instruction->flags & 1u) != 0u) {
            cpu->v[instruction->rd].high |= immediate.high;
        } else {
            cpu->v[instruction->rd].high = 0;
        }
    } else if ((instruction->flags & 4u) != 0u) {
        cpu->v[instruction->rd].low &= ~immediate.low;
        if ((instruction->flags & 1u) != 0u) {
            cpu->v[instruction->rd].high &= ~immediate.high;
        } else {
            cpu->v[instruction->rd].high = 0;
        }
    } else {
        cpu->v[instruction->rd] = immediate;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_MVNI_IMMEDIATE)
    cpu->v[instruction->rd] = duplicate_simd_element(
        (uint64_t)instruction->immediate,
        instruction->bits,
        (instruction->flags & 1) != 0
    );
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_MOVI_D_IMMEDIATE)
    cpu->v[instruction->rd] = (AVZNativeVectorRegister){
        (uint64_t)instruction->immediate,
        (instruction->flags & 1) != 0 ? (uint64_t)instruction->immediate : 0
    };
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOAD_STORE_SIGNED_IMMEDIATE)
    uint64_t base = read_base_register(cpu, instruction->rn);
    uint64_t address = add_signed_offset(base, instruction->immediate);
    uint64_t value = 0;
    if ((instruction->flags & 1u) != 0u) {
        if (!avz_native_dispatch_memory_read(
                read_memory, uses_fast_memory_context, memory_context,
                address, instruction->width, &value)) {
            return 0;
        }
        if ((instruction->flags & 2u) != 0u) {
            value = sign_extend_loaded(value, instruction->bits);
            if ((instruction->flags & 4u) != 0u) {
                value &= UINT64_C(0xffffffff);
            }
        }
        write_register(cpu, instruction->rt, value);
    } else {
        value = read_register(cpu, instruction->rt) &
            mask_for_bits(instruction->bits);
        if (!avz_native_dispatch_memory_write(
                write_memory, uses_fast_memory_context, memory_context,
                address, instruction->width, value)) {
            return 0;
        }
        clear_exclusive_reservation(cpu);
    }
    if ((instruction->flags & 8u) != 0u) {
        write_base_register(
            cpu,
            instruction->rn,
            add_signed_offset(base, instruction->immediate2)
        );
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOAD_STORE_REGISTER_OFFSET)
    uint64_t offset = extended_register_value(read_register(cpu, instruction->rm), instruction->condition)
        << instruction->shift_amount;
    uint64_t address = read_base_register(cpu, instruction->rn) + offset;
    uint64_t value = 0;
    if ((instruction->flags & 1u) != 0u) {
        if (!avz_native_dispatch_memory_read(
                read_memory, uses_fast_memory_context, memory_context,
                address, instruction->width, &value)) {
            return 0;
        }
        if ((instruction->flags & 2u) != 0u) {
            value = sign_extend_loaded(value, instruction->bits);
            if ((instruction->flags & 4u) != 0u) {
                value &= UINT64_C(0xffffffff);
            }
        }
        write_register(cpu, instruction->rt, value);
    } else {
        value = read_register(cpu, instruction->rt) &
            mask_for_bits(instruction->bits);
        if (!avz_native_dispatch_memory_write(
                write_memory, uses_fast_memory_context, memory_context,
                address, instruction->width, value)) {
            return 0;
        }
        clear_exclusive_reservation(cpu);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOAD_STORE_PAIR)
    uint64_t base = read_base_register(cpu, instruction->rn);
    uint64_t first_address = add_signed_offset(base, instruction->immediate);
    uint64_t second_address = first_address + instruction->width;
    if ((instruction->flags & 1) != 0) {
        uint64_t first = 0;
        uint64_t second = 0;
        int used_fast_pair = uses_fast_memory_context &&
            avz_native_fast_memory_read_pair(
                memory_context,
                first_address,
                instruction->width,
                &first,
                &second
            );
        if (!used_fast_pair &&
            (can_access_memory == 0 ||
             !can_access_memory(
                 memory_context,
                 first_address,
                 instruction->width,
                 0
             ) ||
             !can_access_memory(
                 memory_context,
                 second_address,
                 instruction->width,
                 0
             ) ||
             read_memory == 0 ||
             !read_memory(
                 memory_context,
                 first_address,
                 instruction->width,
                 &first
             ) ||
             !read_memory(
                 memory_context,
                 second_address,
                 instruction->width,
                 &second
             ))) {
            return 0;
        }
        if ((instruction->flags & 2) != 0) {
            first = sign_extend_loaded(first, 32);
            second = sign_extend_loaded(second, 32);
        }
        write_register(cpu, instruction->rt, first);
        write_register(cpu, instruction->rd, second);
    } else {
        uint64_t mask = mask_for_bits(instruction->bits);
        uint64_t first = read_register(cpu, instruction->rt) & mask;
        uint64_t second = read_register(cpu, instruction->rd) & mask;
        int used_fast_pair = uses_fast_memory_context &&
            avz_native_fast_memory_write_pair(
                memory_context,
                first_address,
                instruction->width,
                first,
                second
            );
        if (!used_fast_pair &&
            (can_access_memory == 0 ||
             !can_access_memory(
                 memory_context,
                 first_address,
                 instruction->width,
                 1
             ) ||
             !can_access_memory(
                 memory_context,
                 second_address,
                 instruction->width,
                 1
             ) ||
             write_memory == 0 ||
             !write_memory(
                 memory_context,
                 first_address,
                 instruction->width,
                 first
             ) ||
             !write_memory(
                 memory_context,
                 second_address,
                 instruction->width,
                 second
             ))) {
            return 0;
        }
        clear_exclusive_reservation(cpu);
    }
    if ((instruction->flags & 8) != 0) {
        write_base_register(
            cpu,
            instruction->rn,
            add_signed_offset(base, instruction->immediate2)
        );
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOAD_STORE_EXCLUSIVE)
    AVZ_TRY_ATOMIC_PROVIDER();
    uint64_t address = read_base_register(cpu, instruction->rn);
    uint64_t value = 0;
    if ((instruction->flags & 1) != 0) {
        if (uses_fast_memory_context) {
            if (!avz_native_fast_memory_exclusive_read(
                    memory_context,
                    address,
                    instruction->width,
                    &value,
                    &cpu->exclusive_generation
                )) {
                return 0;
            }
        } else if (read_memory == 0 ||
                   !read_memory(memory_context, address, instruction->width, &value)) {
            return 0;
        }
        if ((instruction->flags & 2u) != 0u) {
            atomic_thread_fence(memory_order_acquire);
        }
        write_register(cpu, instruction->rt, value & mask_for_bits(instruction->bits));
        cpu->exclusive_address = address;
        cpu->exclusive_size = instruction->width;
        cpu->exclusive_valid = 1;
    } else {
        if ((instruction->flags & 2u) != 0u) {
            atomic_thread_fence(memory_order_release);
        }
        int reservation_matches = cpu->exclusive_valid != 0 &&
            cpu->exclusive_address == address &&
            cpu->exclusive_size == instruction->width;
        if (reservation_matches) {
            uint64_t store_value = read_register(cpu, instruction->rt) &
                mask_for_bits(instruction->bits);
            if (uses_fast_memory_context) {
                int exclusive_result = avz_native_fast_memory_exclusive_write(
                    memory_context,
                    address,
                    instruction->width,
                    store_value,
                    cpu->exclusive_generation
                );
                if (exclusive_result < 0) {
                    return 0;
                }
                reservation_matches = exclusive_result;
            } else if (write_memory == 0 ||
                       !write_memory(
                           memory_context,
                           address,
                           instruction->width,
                           store_value
                       )) {
                return 0;
            }
        }
        write_register(cpu, instruction->rd, reservation_matches ? 0 : 1);
        clear_exclusive_reservation(cpu);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LSE_ATOMIC)
    AVZ_TRY_ATOMIC_PROVIDER();
    if (!execute_lse_atomic(
            instruction, cpu, uses_fast_memory_context, memory_context)) {
        return 0;
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(LOAD_STORE_EXCLUSIVE_PAIR)
    AVZ_TRY_ATOMIC_PROVIDER();
    uint64_t address = read_base_register(cpu, instruction->rn);
    uint64_t second_address = address + instruction->width;
    uint8_t reservation_size = (uint8_t)(instruction->width * 2u);
    if ((instruction->flags & 1) != 0) {
        uint64_t first = 0;
        uint64_t second = 0;
        if (uses_fast_memory_context) {
            if (!avz_native_fast_memory_exclusive_read_pair(
                    memory_context,
                    address,
                    instruction->width,
                    &first,
                    &second,
                    &cpu->exclusive_generation
                )) {
                return 0;
            }
        } else if (read_memory == 0 ||
                   !read_memory(memory_context, address, instruction->width, &first) ||
                   !read_memory(memory_context, second_address, instruction->width, &second)) {
            return 0;
        }
        if ((instruction->flags & 2u) != 0u) {
            atomic_thread_fence(memory_order_acquire);
        }
        write_register(cpu, instruction->rt, first & mask_for_bits(instruction->bits));
        write_register(cpu, instruction->rd, second & mask_for_bits(instruction->bits));
        cpu->exclusive_address = address;
        cpu->exclusive_size = reservation_size;
        cpu->exclusive_valid = 1;
    } else {
        if ((instruction->flags & 2u) != 0u) {
            atomic_thread_fence(memory_order_release);
        }
        int reservation_matches = cpu->exclusive_valid != 0 &&
            cpu->exclusive_address == address &&
            cpu->exclusive_size == reservation_size;
        if (reservation_matches) {
            uint64_t mask = mask_for_bits(instruction->bits);
            uint64_t first_value = read_register(cpu, instruction->rt) & mask;
            uint64_t second_value = read_register(cpu, instruction->rd) & mask;
            if (uses_fast_memory_context) {
                int exclusive_result =
                    avz_native_fast_memory_exclusive_write_pair(
                        memory_context,
                        address,
                        instruction->width,
                        first_value,
                        second_value,
                        cpu->exclusive_generation
                    );
                if (exclusive_result < 0) {
                    return 0;
                }
                reservation_matches = exclusive_result;
            } else if (write_memory == 0 ||
                       !write_memory(
                           memory_context,
                           address,
                           instruction->width,
                           first_value
                       ) ||
                       !write_memory(
                           memory_context,
                           second_address,
                           instruction->width,
                           second_value
                       )) {
                return 0;
            }
        }
        write_register(cpu, instruction->rm, reservation_matches ? 0 : 1);
        clear_exclusive_reservation(cpu);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_FP_LOAD_STORE_IMMEDIATE)
    uint64_t base = read_base_register(cpu, instruction->rn);
    uint64_t address = add_signed_offset(base, instruction->immediate);
    if ((instruction->flags & 1) != 0) {
        AVZNativeVectorRegister value;
        if (!read_simd_fp_register_memory(
                read_memory, uses_fast_memory_context, memory_context,
                address, instruction->width, &value)) {
            return 0;
        }
        cpu->v[instruction->rt] = value;
    } else if (!write_simd_fp_register_memory(
        write_memory,
        uses_fast_memory_context,
        memory_context,
        address,
        instruction->width,
        cpu->v[instruction->rt]
    )) {
        return 0;
    } else {
        clear_exclusive_reservation(cpu);
    }
    if ((instruction->flags & 8) != 0) {
        write_base_register(
            cpu,
            instruction->rn,
            add_signed_offset(base, instruction->immediate2)
        );
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_FP_LOAD_STORE_REGISTER_OFFSET)
    uint64_t offset = extended_register_value(
        read_register(cpu, instruction->rm),
        instruction->condition
    ) << instruction->shift_amount;
    uint64_t address = read_base_register(cpu, instruction->rn) + offset;
    if ((instruction->flags & 1) != 0) {
        AVZNativeVectorRegister value;
        if (!read_simd_fp_register_memory(
            read_memory,
            uses_fast_memory_context,
            memory_context,
            address,
            instruction->width,
            &value
        )) {
            return 0;
        }
        cpu->v[instruction->rt] = value;
    } else if (!write_simd_fp_register_memory(
        write_memory,
        uses_fast_memory_context,
        memory_context,
        address,
        instruction->width,
        cpu->v[instruction->rt]
    )) {
        return 0;
    } else {
        clear_exclusive_reservation(cpu);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_FP_LOAD_STORE_PAIR)
    uint64_t base = read_base_register(cpu, instruction->rn);
    uint64_t first_address = add_signed_offset(base, instruction->immediate);
    uint64_t second_address = first_address + instruction->width;
    if (uses_fast_memory_context &&
        !avz_flat_check_access(memory_context, first_address, 2u * instruction->width, 1)) return 0;
    if ((instruction->flags & 1) != 0) {
        AVZNativeVectorRegister first;
        AVZNativeVectorRegister second;
        if (!read_simd_fp_register_memory(
                read_memory, uses_fast_memory_context, memory_context,
                first_address, instruction->width, &first) ||
            !read_simd_fp_register_memory(
                read_memory, uses_fast_memory_context, memory_context,
                second_address, instruction->width, &second)) {
            return 0;
        }
        cpu->v[instruction->rt] = first;
        cpu->v[instruction->rd] = second;
    } else if (!write_simd_fp_register_memory(
            write_memory,
            uses_fast_memory_context,
            memory_context,
            first_address,
            instruction->width,
            cpu->v[instruction->rt]
        ) ||
        !write_simd_fp_register_memory(
            write_memory,
            uses_fast_memory_context,
            memory_context,
            second_address,
            instruction->width,
            cpu->v[instruction->rd]
        )) {
        return 0;
    } else {
        clear_exclusive_reservation(cpu);
    }
    if ((instruction->flags & 8) != 0) {
        write_base_register(
            cpu,
            instruction->rn,
            add_signed_offset(base, instruction->immediate2)
        );
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_LOAD_STORE_SINGLE_STRUCTURE_LANE)
    return execute_simd_load_store_single_structure_lane(
        cpu, instruction, read_memory, write_memory,
        uses_fast_memory_context, memory_context);
}

AVZ_INSTRUCTION_HANDLER(SIMD_LOAD_STORE_MULTIPLE_STRUCTURE)
    uint64_t base = read_base_register(cpu, instruction->rn);
    unsigned register_count = instruction->condition;
    if (register_count < 1 || register_count > 4 ||
        (instruction->width != 8 && instruction->width != 16)) {
        return 0;
    }

    if (uses_fast_memory_context &&
        !avz_flat_check_access(memory_context, base, register_count * instruction->width, 1)) return 0;
    if (try_execute_simd_multiple_structure_bulk(
            cpu,
            instruction,
            read_memory,
            write_memory,
            memory_context
        )) {
        return 1;
    }

    if ((instruction->flags & 32u) != 0) {
        unsigned element_bits = instruction->bits;
        unsigned element_bytes = element_bits / 8u;
        unsigned lane_count = (instruction->width * 8u) / element_bits;
        AVZNativeVectorRegister vectors[4] = {{0, 0}, {0, 0}, {0, 0}, {0, 0}};
        size_t transfer_size =
            (size_t)lane_count * register_count * element_bytes;
        uint8_t transfer[64];
        int used_bulk_access = 0;
        if ((instruction->flags & 1u) != 0 &&
            uses_fast_memory_context) {
            used_bulk_access = avz_native_fast_memory_read_bytes(
                memory_context,
                base,
                transfer,
                transfer_size
            );
        } else if ((instruction->flags & 1u) == 0 &&
                   uses_fast_memory_context) {
            for (unsigned structure = 0; structure < register_count; structure++) {
                vectors[structure] =
                    cpu->v[(instruction->rt + structure) & 0x1fu];
            }
            if (pack_interleaved_vectors(
                    vectors,
                    register_count,
                    lane_count,
                    element_bytes,
                    transfer
                )) {
                used_bulk_access = avz_native_fast_memory_write_bytes(
                    memory_context,
                    base,
                    transfer,
                    transfer_size
                );
            }
        }

        if (used_bulk_access) {
            if ((instruction->flags & 1u) != 0) {
                if (!unpack_interleaved_vectors(
                        transfer,
                        register_count,
                        lane_count,
                        element_bytes,
                        vectors
                    )) {
                    return 0;
                }
                for (unsigned structure = 0; structure < register_count; structure++) {
                    cpu->v[(instruction->rt + structure) & 0x1fu] =
                        vectors[structure];
                }
            } else {
                clear_exclusive_reservation(cpu);
            }
            if ((instruction->flags & 8u) != 0) {
                uint64_t increment = (instruction->flags & 16u) != 0
                    ? read_register(cpu, instruction->rm)
                    : (uint64_t)instruction->width * register_count;
                write_base_register(cpu, instruction->rn, base + increment);
            }
            cpu->pc = pc + 4;
            return 1;
        }

        if ((instruction->flags & 1u) == 0) {
            for (unsigned structure = 0; structure < register_count; structure++) {
                vectors[structure] = cpu->v[(instruction->rt + structure) & 0x1fu];
            }
        }
        for (unsigned lane = 0; lane < lane_count; lane++) {
            for (unsigned structure = 0; structure < register_count; structure++) {
                uint64_t address = base +
                    ((uint64_t)lane * register_count + structure) * element_bytes;
                if ((instruction->flags & 1u) != 0) {
                    uint64_t value;
                    if (!avz_native_dispatch_memory_read(
                            read_memory,
                            uses_fast_memory_context,
                            memory_context,
                            address,
                            (uint8_t)element_bytes,
                            &value
                        )) {
                        return 0;
                    }
                    write_vector_element(&vectors[structure], lane, element_bits, value);
                } else {
                    uint64_t value = read_vector_element(
                        cpu,
                        (instruction->rt + structure) & 0x1fu,
                        lane,
                        element_bits
                    );
                    if (!avz_native_dispatch_memory_write(
                            write_memory,
                            uses_fast_memory_context,
                            memory_context,
                            address,
                            (uint8_t)element_bytes,
                            value
                        )) {
                        return 0;
                    }
                }
            }
        }
        if ((instruction->flags & 1u) != 0) {
            for (unsigned structure = 0; structure < register_count; structure++) {
                cpu->v[(instruction->rt + structure) & 0x1fu] = vectors[structure];
            }
        } else {
            clear_exclusive_reservation(cpu);
        }
        if ((instruction->flags & 8u) != 0) {
            uint64_t increment = (instruction->flags & 16u) != 0
                ? read_register(cpu, instruction->rm)
                : (uint64_t)instruction->width * register_count;
            write_base_register(cpu, instruction->rn, base + increment);
        }
        cpu->pc = pc + 4;
        return 1;
    }

    for (unsigned index = 0; index < register_count; index++) {
        unsigned vector_register = (instruction->rt + index) & 0x1fu;
        uint64_t address = base + (uint64_t)index * instruction->width;
        if ((instruction->flags & 1u) != 0) {
            AVZNativeVectorRegister value;
            if (!read_simd_fp_register_memory(
                read_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                &value
            )) {
                return 0;
            }
            cpu->v[vector_register] = value;
        } else if (!write_simd_fp_register_memory(
            write_memory,
            uses_fast_memory_context,
            memory_context,
            address,
            instruction->width,
            cpu->v[vector_register]
        )) {
            return 0;
        }
    }
    if ((instruction->flags & 1u) == 0) {
        clear_exclusive_reservation(cpu);
    }
    if ((instruction->flags & 8u) != 0) {
        uint64_t increment = (instruction->flags & 16u) != 0
            ? read_register(cpu, instruction->rm)
            : (uint64_t)instruction->width * register_count;
        write_base_register(cpu, instruction->rn, base + increment);
    }
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_DUPLICATE_VECTOR_ELEMENT)
    execute_simd_duplicate_vector_element(cpu, instruction);
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_SCALAR_SHIFT_LEFT_IMMEDIATE)
    cpu->v[instruction->rd] = (AVZNativeVectorRegister){
        cpu->v[instruction->rn].low << instruction->shift_amount,
        0
    };
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_ADD_ACROSS_VECTOR)
    unsigned vector_bits = (instruction->flags & 1u) != 0 ? 128u : 64u;
    unsigned lane_count = vector_bits / instruction->bits;
    unsigned widens = instruction->flags & 2u;
    unsigned is_unsigned = instruction->flags & 4u;
    unsigned result_bits = widens != 0 ? instruction->bits * 2u : instruction->bits;
    uint64_t result = 0;
    if ((instruction->flags & 8u) != 0) {
        int is_minimum = (instruction->flags & 16u) != 0;
        result = read_vector_element(cpu, instruction->rn, 0, instruction->bits);
        for (unsigned lane = 1; lane < lane_count; lane++) {
            uint64_t element = read_vector_element(cpu, instruction->rn, lane, instruction->bits);
            if (is_unsigned != 0) {
                if ((is_minimum && element < result) || (!is_minimum && element > result)) {
                    result = element;
                }
            } else {
                int64_t signed_result = sign_extend_u64(result, instruction->bits);
                int64_t signed_element = sign_extend_u64(element, instruction->bits);
                if ((is_minimum && signed_element < signed_result) ||
                    (!is_minimum && signed_element > signed_result)) {
                    result = element;
                }
            }
        }
    } else {
        for (unsigned lane = 0; lane < lane_count; lane++) {
            result += widens != 0 && is_unsigned == 0
                ? sign_extend_vector_element(cpu, instruction->rn, lane, instruction->bits)
                : read_vector_element(cpu, instruction->rn, lane, instruction->bits);
        }
    }
    cpu->v[instruction->rd] = (AVZNativeVectorRegister){
        result & mask_for_bits(result_bits),
        0
    };
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_PAIRWISE_ADD_LONG)
    unsigned source_vector_bits = (instruction->flags & 1u) != 0 ? 128u : 64u;
    unsigned source_lane_count = source_vector_bits / instruction->bits;
    unsigned destination_bits = instruction->bits * 2u;
    int is_unsigned = (instruction->flags & 2u) != 0;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < source_lane_count / 2u; lane++) {
        uint64_t sum;
        if (is_unsigned) {
            uint64_t first = read_vector_element(cpu, instruction->rn, lane * 2u, instruction->bits);
            uint64_t second = read_vector_element(cpu, instruction->rn, lane * 2u + 1u, instruction->bits);
            sum = first + second;
        } else {
            int64_t first = (int64_t)sign_extend_vector_element(
                cpu,
                instruction->rn,
                lane * 2u,
                instruction->bits
            );
            int64_t second = (int64_t)sign_extend_vector_element(
                cpu,
                instruction->rn,
                lane * 2u + 1u,
                instruction->bits
            );
            sum = (uint64_t)(first + second);
        }
        if ((instruction->flags & 4u) != 0u) {
            sum += read_vector_element(cpu, instruction->rd, lane, destination_bits);
        }
        write_vector_element(&result, lane, destination_bits, sum);
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

AVZ_INSTRUCTION_HANDLER(SIMD_PAIRWISE_ADD)
    if ((instruction->flags & 2u) != 0u) {
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){
            cpu->v[instruction->rn].low + cpu->v[instruction->rn].high,
            0
        };
        cpu->pc = pc + 4;
        return 1;
    }
    unsigned vector_bits = (instruction->flags & 1u) != 0u ? 128u : 64u;
    unsigned lane_count = vector_bits / instruction->bits;
    unsigned result_half = lane_count / 2u;
    uint64_t element_mask = mask_for_bits(instruction->bits);
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < result_half; lane++) {
        uint64_t lhs = read_vector_element(
            cpu,
            instruction->rn,
            lane * 2u,
            instruction->bits
        );
        uint64_t rhs = read_vector_element(
            cpu,
            instruction->rn,
            lane * 2u + 1u,
            instruction->bits
        );
        write_vector_element(
            &result,
            lane,
            instruction->bits,
            (lhs + rhs) & element_mask
        );

        lhs = read_vector_element(
            cpu,
            instruction->rm,
            lane * 2u,
            instruction->bits
        );
        rhs = read_vector_element(
            cpu,
            instruction->rm,
            lane * 2u + 1u,
            instruction->bits
        );
        write_vector_element(
            &result,
            result_half + lane,
            instruction->bits,
            (lhs + rhs) & element_mask
        );
    }
    cpu->v[instruction->rd] = result;
    cpu->pc = pc + 4;
    return 1;
}

#undef AVZ_TRY_ATOMIC_PROVIDER
#undef AVZ_INSTRUCTION_HANDLER
#undef read_memory
#undef write_memory
#undef can_access_memory
#undef read_system_register
#undef write_system_register
#undef execute_system_instruction
#undef exception_return
#undef synchronous_exception
#undef wait
#undef uses_fast_memory_context
#undef memory_context

static const AVZInstructionHandler avz_instruction_handlers[AVZ_NATIVE_OP_COUNT] = {
#define AVZ_ENTRY(name) [AVZ_NATIVE_OP_##name] = avz_execute_##name
    AVZ_ENTRY(NOP),
    AVZ_ENTRY(HALT),
    AVZ_ENTRY(ADR),
    AVZ_ENTRY(CBZ),
    AVZ_ENTRY(TBZ),
    AVZ_ENTRY(BCOND),
    AVZ_ENTRY(ADD_SUB_IMMEDIATE),
    AVZ_ENTRY(MOVE_WIDE),
    AVZ_ENTRY(ADD_SUB_SHIFTED_REGISTER),
    AVZ_ENTRY(BRANCH),
    AVZ_ENTRY(LOAD_STORE_UNSIGNED_IMMEDIATE),
    AVZ_ENTRY(LOAD_STORE_SIGNED_IMMEDIATE),
    AVZ_ENTRY(LOAD_STORE_REGISTER_OFFSET),
    AVZ_ENTRY(LOAD_STORE_PAIR),
    AVZ_ENTRY(LOGICAL_SHIFTED_REGISTER),
    AVZ_ENTRY(LOGICAL_IMMEDIATE),
    AVZ_ENTRY(REGISTER_BRANCH),
    AVZ_ENTRY(CONDITIONAL_SELECT),
    AVZ_ENTRY(BITFIELD_MOVE),
    AVZ_ENTRY(DATA_PROCESSING_ONE_SOURCE),
    AVZ_ENTRY(DATA_PROCESSING_TWO_SOURCE),
    AVZ_ENTRY(LOAD_LITERAL),
    AVZ_ENTRY(CONDITIONAL_COMPARE_REGISTER),
    AVZ_ENTRY(CONDITIONAL_COMPARE_IMMEDIATE),
    AVZ_ENTRY(ADD_SUB_EXTENDED_REGISTER),
    AVZ_ENTRY(MULTIPLY_ADD_SUBTRACT),
    AVZ_ENTRY(SIGNED_MULTIPLY_LONG_ADD_SUBTRACT),
    AVZ_ENTRY(UNSIGNED_MULTIPLY_LONG_ADD_SUBTRACT),
    AVZ_ENTRY(LOAD_ACQUIRE_STORE_RELEASE),
    AVZ_ENTRY(ADD_SUB_CARRY),
    AVZ_ENTRY(EXTRACT_REGISTER),
    AVZ_ENTRY(SIGNED_MULTIPLY_HIGH),
    AVZ_ENTRY(UNSIGNED_MULTIPLY_HIGH),
    AVZ_ENTRY(SIMD_MOVE_VECTOR_ELEMENT_TO_GENERAL),
    AVZ_ENTRY(FP_SCALAR_GENERAL_MOVE),
    AVZ_ENTRY(FP_SCALAR_REGISTER_MOVE),
    AVZ_ENTRY(SIMD_SCALAR_SIGNED_INTEGER_TO_FP),
    AVZ_ENTRY(SIMD_INSERT_GENERAL_TO_ELEMENT),
    AVZ_ENTRY(SIMD_SIGNED_SHIFT_LONG_S_TO_D),
    AVZ_ENTRY(SIMD_ADD_VECTOR),
    AVZ_ENTRY(SIMD_DUPLICATE_GENERAL),
    AVZ_ENTRY(SIMD_MOVI_ZERO),
    AVZ_ENTRY(SIMD_MOVI_BYTE),
    AVZ_ENTRY(SIMD_MVNI_IMMEDIATE),
    AVZ_ENTRY(SIMD_MOVI_D_IMMEDIATE),
    AVZ_ENTRY(SIMD_TABLE_LOOKUP),
    AVZ_ENTRY(SIMD_PERMUTE_TWO_VECTOR),
    AVZ_ENTRY(LOAD_STORE_EXCLUSIVE),
    AVZ_ENTRY(LOAD_STORE_EXCLUSIVE_PAIR),
    AVZ_ENTRY(SIMD_FP_LOAD_STORE_IMMEDIATE),
    AVZ_ENTRY(SIMD_FP_LOAD_STORE_PAIR),
    AVZ_ENTRY(FP_INTEGER_TO_SCALAR_FP),
    AVZ_ENTRY(FP_SCALAR_ARITHMETIC),
    AVZ_ENTRY(FP_SCALAR_CONDITIONAL_SELECT),
    AVZ_ENTRY(FP_SCALAR_COMPARE),
    AVZ_ENTRY(FP_SCALAR_CONVERT_TO_INTEGER),
    AVZ_ENTRY(SIMD_COMPARE_EQUAL_VECTOR),
    AVZ_ENTRY(SIMD_COUNT_SET_BITS),
    AVZ_ENTRY(SIMD_ORR_VECTOR),
    AVZ_ENTRY(FP_SCALAR_IMMEDIATE_MOVE),
    AVZ_ENTRY(SIMD_UNSIGNED_MAX_PAIRWISE),
    AVZ_ENTRY(SIMD_MOVI_WORD_IMMEDIATE),
    AVZ_ENTRY(SIMD_FP_LOAD_STORE_REGISTER_OFFSET),
    AVZ_ENTRY(FP_SCALAR_CONVERT_PRECISION),
    AVZ_ENTRY(SIMD_LOAD_STORE_SINGLE_STRUCTURE_LANE),
    AVZ_ENTRY(SYSTEM_REGISTER_READ),
    AVZ_ENTRY(SYSTEM_REGISTER_WRITE),
    AVZ_ENTRY(BARRIER),
    AVZ_ENTRY(SYSTEM_INSTRUCTION),
    AVZ_ENTRY(EXCEPTION_RETURN),
    AVZ_ENTRY(PSTATE_IMMEDIATE),
    AVZ_ENTRY(SYNCHRONOUS_EXCEPTION),
    AVZ_ENTRY(WAIT),
    AVZ_ENTRY(SIMD_LOAD_STORE_MULTIPLE_STRUCTURE),
    AVZ_ENTRY(SIMD_DUPLICATE_VECTOR_ELEMENT),
    AVZ_ENTRY(SIMD_SCALAR_SHIFT_LEFT_IMMEDIATE),
    AVZ_ENTRY(SIMD_ADD_ACROSS_VECTOR),
    AVZ_ENTRY(FP_SCALAR_FUSED_MULTIPLY_ADD),
    AVZ_ENTRY(FP_SCALAR_UNARY),
    AVZ_ENTRY(SIMD_SCALAR_FP_ABSOLUTE_DIFFERENCE),
    AVZ_ENTRY(SIMD_FP_IMMEDIATE_MOVE),
    AVZ_ENTRY(FP_SCALAR_NEGATED_MULTIPLY),
    AVZ_ENTRY(SIMD_PAIRWISE_ADD_LONG),
    AVZ_ENTRY(FP_SCALAR_CONDITIONAL_COMPARE),
    AVZ_ENTRY(FP_SCALAR_ROUND_INTEGRAL),
    AVZ_ENTRY(SIMD_INTEGER_NEGATE),
    AVZ_ENTRY(SIMD_SHIFT_LEFT_IMMEDIATE),
    AVZ_ENTRY(SIMD_MULTIPLY_LONG),
    AVZ_ENTRY(SIMD_NARROW_HIGH),
    AVZ_ENTRY(SIMD_BITWISE_NOT),
    AVZ_ENTRY(SIMD_SATURATING_ADD_SUBTRACT),
    AVZ_ENTRY(SIMD_SHIFT_RIGHT_IMMEDIATE),
    AVZ_ENTRY(SIMD_INSERT_VECTOR_ELEMENT),
    AVZ_ENTRY(SIMD_UNSIGNED_SHIFT_REGISTER),
    AVZ_ENTRY(FP_SCALAR_MINMAX),
    AVZ_ENTRY(SIMD_INTEGER_MINMAX),
    AVZ_ENTRY(SIMD_REVERSE_ELEMENTS),
    AVZ_ENTRY(SIMD_EXTRACT_VECTOR),
    AVZ_ENTRY(SIMD_FP_CONVERT_NARROW_WIDEN),
    AVZ_ENTRY(SIMD_FP_COMPARE_VECTOR),
    AVZ_ENTRY(SIMD_PAIRWISE_ADD),
    AVZ_ENTRY(FP_RECIPROCAL_ESTIMATE),
    AVZ_ENTRY(FP_RECIPROCAL_STEP),
    AVZ_ENTRY(SIMD_FP_CONVERT_TO_INTEGER),
    AVZ_ENTRY(SIMD_COUNT_LEADING_ZEROS),
    AVZ_ENTRY(LSE_ATOMIC),
    AVZ_ENTRY(SIMD_FP_LOAD_LITERAL),
    AVZ_ENTRY(SIMD_SATURATING_MULTIPLY_HIGH),
    AVZ_ENTRY(SIMD_HALVING_ADD_SUBTRACT),
    AVZ_ENTRY(SIMD_SHA256),
    AVZ_ENTRY(CLEAR_EXCLUSIVE),
#undef AVZ_ENTRY
};

static inline AVZInstructionHandler avz_instruction_handler(unsigned kind) {
    return kind < AVZ_NATIVE_OP_COUNT ? avz_instruction_handlers[kind] : NULL;
}
