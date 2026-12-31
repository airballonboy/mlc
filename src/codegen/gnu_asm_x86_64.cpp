#include "codegen/gnu_asm_x86_64.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>
#include "ast/all.h"
#include "ast/walk_node.h"
#include "codegen/asm_instruction.h"
#include "instruction.h"
#include "context.h"
#include "operations.h"
#include "platform.h"
#include "tools/logger.h"
#include "tools/format.h"
#include "type_system/kind.h"
#include "type_system/struct.h"
#include "type_system/type_info.h"

int op = 0;
#define MAX_STRING_SIZE 2048
size_t current_string_count = 0;
size_t label_count = 0;
#define DEBUG_NODES false

#define WARNING(...) mlog::println("\nWarning: {}\n", mlog::format(__VA_ARGS__))


Memory gnu_asm::emitLoad(Load_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitLoad [name: {}, type: {}]", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset, nd->var.name, nd->var.type.info.name);
    if (DEBUG_NODES) output.appendf("    // emitLoad\n");
    auto reg = nd->var.type.info.kind == Kind::Float ? get_available_float_reg() : get_available_int_reg();
    Memory mem;
    if (nd->var.type.qualifiers & Qualifier::literal) {
        if (nd->var.type.info.kind == Kind::Int)
            mov.append(nd->var.Int_val, reg);
        else if (nd->var.type.info.kind == Kind::String)
            lea.append(nd->var.name, Rip, reg);
        else if (nd->var.type.info.kind == Kind::Float) {
            movs.append(nd->var.name, Rip, reg);
            mem =  mem_reg(reg, nd->var.type);
        } else
            TODO("unknown type of literal");
        mem = mem_reg(reg, nd->var.type);
    } else if (nd->var.type.qualifiers & Qualifier::global) {
        mov.append(mem_global(nd->var.name.c_str(), Rip, nd->var.type), mem_reg(reg), nd->var.size);
        mem = mem_reg(reg, nd->var.type);
    } else if (nd->var.parent != nullptr) {
        mov_member(nd->var, reg);
        if (nd->var.size > 8) {
            mem = mem_reg(reg, make_ptr(nd->var.type));
        } else {
            mem = mem_reg(reg, nd->var.type);
        }
    } else {
        if (nd->var.size <= 8) {
            if (nd->var.type.info.kind == Kind::Float) {
                movs.append(mem_off(-nd->var.offset, Rbp, nd->var.type), mem_reg(reg, nd->var.type), nd->var.size);
                mem = mem_reg(reg, nd->var.type);
            } else {
                mov.append(mem_off(-nd->var.offset, Rbp, nd->var.type), mem_reg(reg, nd->var.type), nd->var.size);
                mem = mem_reg(reg, nd->var.type);
            }
        } else if (nd->var.size <= 16) {
            lea.append(mem_off(-nd->var.offset, Rbp, nd->var.type), mem_reg(reg, nd->var.type));
            mem = mem_reg(reg, make_ptr(nd->var.type));
        } else {
            lea.append(mem_off(-nd->var.offset, Rbp, nd->var.type), mem_reg(reg, nd->var.type));
            mem = mem_reg(reg, make_ptr(nd->var.type));
        }
    }
    return mem;
}

Memory gnu_asm::emitRef(Ref_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitRef", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitRef\n");
    auto reg = get_available_int_reg();
    if (nd->lhs.parent != nullptr) {
        nd->lhs.deref_count = -1;
        mov_member(nd->lhs, reg);
    } else {
        lea.append(-nd->lhs.offset, Rbp, reg);
    }
    return mem_reg(reg, make_ptr(nd->lhs.type));
}
Memory gnu_asm::emitDeref(Deref_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitDeref", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitDeref\n");
    auto lhs = nd->lhs->codegen(*this);
    assert(lhs.type.info.kind == Kind::Pointer || lhs.type.info.id == TypeIds.at("pointer"));
    assert(lhs.asm_mem.type == AsmType::Reg);
    assert(lhs.type.ptr_data->pointee->info.size <= 8);
    mov.append(0, lhs.asm_mem.reg, lhs.asm_mem.reg, lhs.type.ptr_data->pointee->info.size);
    return lhs;
}

Memory gnu_asm::emitCall(Call_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitCall", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitCall\n");
    Memory ret_mem = {};
    auto ret_type = *nd->func.type.func_data->return_type;
    auto ret_in_mem = false;
    if (ret_type.info.kind != Kind::Pointer) {
        if ((m_program->platform == Platform::Windows && ret_type.info.size > 8) ||
            (m_program->platform == Platform::Linux && ret_type.info.size > 16))
        {
            assert(ret_type.info.id != TypeId::Void);
            assert(ret_type.info.kind != Kind::Void);
            auto ret_ptr = Ref_Ast::make_node(nd->ret_addr);
            nd->args.emplace(nd->args.begin(), ret_ptr);
            nd->func.arguments.emplace(nd->func.arguments.begin(), Variable{.type=ret_type, .name="ret_addr"});
            ret_in_mem = true;
        }
    }

    call_func(nd->func, nd->args, &ret_mem);

    if (ret_type.info.kind != Kind::Void) {
        if (m_program->platform == Platform::Windows) {
            if (ret_type.info.kind == Kind::Float) {
                return mem_reg(Xmm0, ret_type);
            } else if (nd->func.type.func_data->return_type->info.size <= 8 || nd->func.type.info.kind == Kind::Pointer) {
                return mem_reg(Rax, ret_type);
            } else {
                return mem_off(-nd->ret_addr.offset, Rbp, nd->ret_addr.type);
            }
        } else {
            if (nd->func.type.func_data->return_type->info.size <= 8 || nd->func.type.info.kind == Kind::Pointer) {
                if (ret_type.info.kind == Kind::Float) {
                    reserve_mem(mem_reg(Xmm0));
                    return mem_reg(Xmm0, ret_type);
                } else if (ret_type.info.kind == Kind::Struct) {
                    if (Struct::get_from_name(ret_type.info.name, m_program->struct_storage).is_float_only) {
                        reserve_mem(mem_reg(Xmm0));
                        return mem_reg(Xmm0, ret_type);
                    } else {
                        reserve_mem(mem_reg(Rax));
                        return mem_reg(Rax, ret_type);
                    }
                } else {
                    reserve_mem(mem_reg(Rax));
                    return mem_reg(Rax, ret_type);
                }
            } else if (nd->func.type.func_data->return_type->info.size <= 16) {
                if (Struct::get_from_name(ret_type.info.name, m_program->struct_storage).is_float_only) {
                    return mem_2reg(Xmm0, Xmm1, ret_type);
                } else {
                    Register slots[2] = {Xmm0, Xmm1};
                    bool first_xmm = true;
                    size_t current_size = 0;
                    size_t i = 0;
                    for (auto elem : Struct::get_from_name(ret_type.info.name, m_program->struct_storage).var_storage) {
                        current_size += elem.size;
                        if (current_size <= 8) {
                            if (elem.type.info.kind == Kind::Float) {
                                slots[0] = (slots[0]._64 == Xmm0._64) ? Xmm0 : Rax;
                            } else {
                                slots[0] = Rax;
                            }
                            if (slots[0]._64 != Xmm0._64) {
                                first_xmm = false;
                                slots[1] = Xmm0;
                            }
                        } else {
                            if (elem.type.info.kind == Kind::Float) {
                                if (first_xmm)
                                    slots[1] = (slots[1]._64 == Xmm1._64) ? Xmm1 : Rax;
                                else
                                    slots[1] = (slots[1]._64 == Xmm0._64) ? Xmm0 : Rdx;
                            } else {
                                if (first_xmm)
                                    slots[1] = Rax;
                                else 
                                    slots[1] = Rdx;
                            }
                        }
                    }
                    return mem_2reg(slots[0], slots[1], ret_type);
                }
            } else {
                return mem_off(-nd->ret_addr.offset, Rbp, nd->ret_addr.type);
            }
        }
    }
    // TODO: should return none
    return mem_reg(Rax);
}
void gnu_asm::emitReturn(Return_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitReturn", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitReturn\n");
    auto ret_type = *m_func->type.func_data->return_type;
    auto ret = nd->ret->codegen(*this);
    if (m_program->platform == Platform::Windows) {
        if (ret_type.info.kind == Kind::Float) {
            mov.append(ret, mem_reg(Xmm0));
        } else if (ret_type.info.size <= 8 || ret_type.info.kind == Kind::Pointer) {
            mov.append(ret, mem_reg(Rax));
        } else {
            int8_t it = m_func->is_member ? 1 : 0;
            m_func->arguments[it].deref_count = 1;

            output.append("    cld\n");
            mov.append(mem_off(-m_func->arguments[it].offset, Rbp), mem_reg(Rdi));
            if (ret.type.info.kind == Kind::Pointer) {
                mov.append(ret, mem_reg(Rsi));
                mov.append(ret_type.info.size, Rcx, 8);
            } else {
                TODO("copy structs");
            }
            output.append("    rep movsb\n");
        }
    } else if (m_program->platform == Platform::Linux) {
        if (ret_type.info.size <= 8 || m_func->type.info.kind == Kind::Pointer) {
            if (ret_type.info.kind == Kind::Float) {
                mov.append(ret, mem_reg(Xmm0), ret_type.info.size);
            } else if (ret_type.info.kind == Kind::Struct) {
                if (Struct::get_from_name(ret_type.info.name, m_program->struct_storage).is_float_only) {
                    mov.append(ret, mem_reg(Xmm0), ret_type.info.size);
                } else 
                    mov.append(ret, mem_reg(Rax), ret_type.info.size);
            } else {
                mov.append(ret, mem_reg(Rax), ret_type.info.size);
            }
        } else if (ret_type.info.size <= 16) {
            if (Struct::get_from_name(ret_type.info.name, m_program->struct_storage).is_float_only) {
                size_t size = ret_type.info.size;
                assert(ret.asm_mem.type == AsmType::Reg);
                assert(ret.type.info.kind == Kind::Pointer);
                movs.append(mem_off(0, ret.asm_mem.reg), mem_reg(Xmm0), 8);
                movs.append(mem_off(8, ret.asm_mem.reg), mem_reg(Xmm1), ret_type.info.size - 8);
            } else {
                if (ret.asm_mem.reg._64 == Rax._64) {
                    auto r = get_available_int_reg();
                    assert(r._64 != Rax._64);
                    mov.append(ret, mem_reg(r), 8);
                    ret = mem_reg(r, ret.type);
                }
                Register slots[2] = {Xmm0, Xmm1};
                AsmInstruction* mov_insts[2] = {&mov, &mov};
                bool first_xmm = true;
                size_t current_size = 0;
                size_t i = 0;
                for (auto elem : Struct::get_from_name(ret_type.info.name, m_program->struct_storage).var_storage) {
                    current_size += elem.size;
                    if (current_size <= 8) {
                        if (elem.type.info.kind == Kind::Float) {
                            slots[0] = (slots[0]._64 == Xmm0._64) ? Xmm0 : Rax;
                            mov_insts[0] = (slots[0]._64 == Xmm0._64) ? &movs : &mov;
                        } else {
                            slots[0] = Rax;
                            mov_insts[0] = &mov;
                        }
                        if (slots[0]._64 != Xmm0._64) {
                            first_xmm = false;
                            slots[1] = Xmm0;
                            mov_insts[1] = &movs;
                        }
                    } else {
                        if (elem.type.info.kind == Kind::Float) {
                            if (first_xmm) {
                                slots[1] = (slots[1]._64 == Xmm1._64) ? Xmm1 : Rax;
                                mov_insts[1] = (slots[1]._64 == Xmm1._64) ? &movs : &mov;
                            } else {
                                slots[1] = (slots[1]._64 == Xmm0._64) ? Xmm0 : Rdx;
                                mov_insts[1] = (slots[1]._64 == Xmm0._64) ? &movs : &mov;
                            }
                        } else {
                            if (first_xmm) {
                                slots[1] = Rax;
                                mov_insts[1] = &mov;
                            } else {
                                slots[1] = Rdx;
                                mov_insts[1] = &mov;
                            }
                        }
                    }
                }
                size_t size = ret_type.info.size;
                assert(ret.asm_mem.type == AsmType::Reg);
                assert(ret.type.info.kind == Kind::Pointer);
                mov_insts[0]->append(mem_off(0, ret.asm_mem.reg), mem_reg(slots[0]), 8);
                mov_insts[1]->append(mem_off(8, ret.asm_mem.reg), mem_reg(slots[1]), ret_type.info.size - 8);
            }
        } else {
            int8_t it = m_func->is_member ? 1 : 0;
            m_func->arguments[it].deref_count = 1;

            output.append("    cld\n");
            mov.append(mem_off(-m_func->arguments[it].offset, Rbp), mem_reg(Rdi));
            if (ret.type.info.kind == Kind::Pointer) {
                mov.append(ret, mem_reg(Rsi));
                mov.append(ret_type.info.size, Rcx, 8);
            } else {
                TODO("copy structs");
            }
            output.append("    rep movsb\n");
        }
    }
    add.append(m_func->stack_size, Rsp);
    function_epilogue();
    output.append("    ret\n");
    free_mem(ret);
}
Memory gnu_asm::getVarPtr(Variable var) {
    if (DEBUG_NODES) mlog::println(" getVarPtr [type: {}]", var.type.info.name);
    if (DEBUG_NODES) output.appendf("    // getVarPtr\n");
    Memory mem;
    if (var.parent == nullptr) {
        mem = mem_off(-var.offset, Rbp, var.type);
    } else {
        mem = get_member_ptr(var);
    }
    mem.type = var.type;
    return mem;
}
Memory gnu_asm::emitStore(Store_Ast* nd) {
    auto lhs = nd->lhs->codegen_ptr(*this);
    auto rhs = nd->rhs->codegen(*this);
    if (rhs.type.info.kind == Kind::Float) cast_float_size(rhs, rhs.type.info.size, lhs.type.info.size);
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitStore [type: {}]", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset, lhs.type.info.name);
    if (DEBUG_NODES) output.appendf("    // emitStore\n");
    assert(lhs.asm_mem.type == AsmType::OffReg);
    if (lhs.type.info.size > 16) {
        output.appendf("    cld\n");
        if (rhs.type.info.kind == Kind::Pointer) {
            mov.append(rhs, mem_reg(Rsi));
        } else {
            lea.append(rhs, mem_reg(Rsi));
        }
        lea.append(lhs, mem_reg(Rdi));
        mov.append(lhs.type.info.size, Rcx);
        output.appendf("    rep movsb\n");
    } else if (lhs.type.info.size > 8) {
        if (rhs.asm_mem.type == AsmType::TWO_Reg) {
            mov.append(rhs, lhs, lhs.type.info.size);
        } else {
            assert(rhs.type.info.kind == Kind::Pointer);
            auto reg = get_available_int_reg();
            if (reg._64 == rhs.asm_mem.reg._64) {
                auto r = get_available_int_reg();
                reg = r;
            }
            if (reg._64 == lhs.asm_mem.reg._64) {
                auto r = get_available_int_reg();
                reg = r;
            }
            mov.append(mem_off(0, rhs.asm_mem.reg), mem_reg(reg), 8);
            mov.append(mem_reg(reg), lhs, 8);
            mov.append(mem_off(8, rhs.asm_mem.reg), mem_reg(reg), lhs.type.info.size - 8);
            mov.append(mem_reg(reg), mem_off(lhs.asm_mem.off + 8, lhs.asm_mem.off_reg), lhs.type.info.size - 8);
            free_int_reg(reg);
        }
    } else {
        if (xmm.contains(rhs.asm_mem.reg._64))
            (lhs.type.info.size < 8 ? movs : mov).append(rhs, lhs, lhs.type.info.size);
        else
            mov.append(rhs, lhs, lhs.type.info.size);
    }
    free_mem(lhs);
    free_mem(rhs);
    return lhs;
}
Memory gnu_asm::emitBinOp(BinOp_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitBinOp", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitBinOp {}\n", nd->type.info.size);
    auto lhs = nd->lhs->codegen(*this);
    auto rhs = nd->rhs->codegen(*this);
    auto is_float_op = lhs.type.info.kind == Kind::Float || rhs.type.info.kind == Kind::Float;
    auto op_size = nd->type.info.size;
    auto bin_op = get_binop(nd->binop, is_float_op);
    bool is_bool = (nd->binop > BinOp::BEGIN_BOOL_OP && nd->binop < BinOp::END_BOOL_OP) ? true : false;
    if (op_size < 2 && !is_bool) op_size = 2;
    Memory out_reg;
    if (is_bool)
        out_reg = mem_reg(get_available_int_reg(), type_infos.at("bool"));
    else if (is_float_op)
        out_reg = mem_reg(get_available_float_reg(), nd->type);
    else
        out_reg = mem_reg(get_available_int_reg(), nd->type);
    auto& mov_inst = is_float_op ? movs : mov;

    if (is_float_op) {
        size_t cast_size = is_bool ? std::max(nd->lhs->type.info.size, nd->lhs->type.info.size) : nd->type.info.size;
        cast_float_size(lhs, nd->lhs->type.info.size, cast_size);
        cast_float_size(rhs, nd->rhs->type.info.size, cast_size);
    }
    
    switch (nd->binop) {
        case BinOp::SUB:
        case BinOp::MUL: 
        case BinOp::ADD: 
            bin_op.append(rhs, lhs, op_size);
            mov_inst.append(lhs, out_reg, op_size);
            break;
        case BinOp::DIV:
        case BinOp::MOD:
            if (is_float_op) {
                if (nd->binop == BinOp::MOD) TODO("no operator mod for floats");
                bin_op.append(rhs, lhs, op_size);
                mov_inst.append(lhs, out_reg, op_size);
            } else {
                mov.append(lhs, mem_reg(Rax));
                output.append("    cqto\n");
                bin_op.append(rhs, op_size);
                if (nd->binop != BinOp::DIV) {
                    mov.append(Rdx, Rax, op_size);
                }
                mov.append(mem_reg(Rax), out_reg, op_size);
            }
            break;
        case BinOp::EQ:
        case BinOp::NE:
        case BinOp::LT:
        case BinOp::LE:
        case BinOp::GT:
        case BinOp::GE:
            bin_op.append(rhs, lhs, op_size);
            get_compare_binop(nd->binop, is_float_op).append(out_reg, 1);
            if (op_size != 1)
                movzb.append(out_reg, out_reg, op_size);
            break;
        case BinOp::LAND:
        case BinOp::LOR:
             test.append(lhs, lhs, op_size);
             setne.append(lhs, 1);

             test.append(rhs, rhs, op_size);
             setne.append(rhs, 1);

             bin_op.append(rhs, lhs, 1);
             if (op_size != 1)
                 movzb.append(lhs, out_reg, op_size);
             else
                 mov.append(lhs, out_reg, op_size);
            break;
        default:
            mlog::println(stderr, "[Error] Unkown Binary Operation");
    }
    free_mem(lhs);
    free_mem(rhs);
    return out_reg;
}
void count_labels(AstNode* n, int& label_count_) {
    if (auto if_ = dynamic_cast<If_Ast*>(n)) {
        label_count_ += 1;
        if (if_->else_block) label_count_ += 1;
    } else if (auto loop = dynamic_cast<Loop_Ast*>(n)) {
        label_count_ += 1;
    }
}
void gnu_asm::emitIf(If_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitIf", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitIf\n");
    assert(nd->then_block);
    int if_label_count = 0;
    walk_nodes(nd->then_block.get(), count_labels, if_label_count);
    auto if_label = mlog::format("{}", label_count + if_label_count);
    std::string else_label;
    emitJumpIfNot(JumpIfNot_Ast::make_node(if_label, nd->cond).get());
    nd->then_block->codegen(*this);
    if (nd->else_block) {
        int else_label_count = 0;
        walk_nodes(nd->else_block.get(), [](AstNode* n, int& label_count_) {
            if (auto if_ = dynamic_cast<If_Ast*>(n)) {
                label_count_ += 1;
                if (if_->else_block) label_count_ += 1;
            }
        }, else_label_count);
        else_label = mlog::format("{}", label_count + 1 + else_label_count);
        output.appendf("    jmp .L{}\n", else_label);
    }
    output.appendf("  .L{}:\n", if_label);
    label_count += 1;
    if (nd->else_block) {
        nd->else_block->codegen(*this);
        output.appendf("  .L{}:\n", else_label);
        label_count += 1;
    }
}
void gnu_asm::emitLoop(Loop_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitLoop", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitLoop\n");
    assert(nd->do_block);
    auto pre_loop_label = mlog::format("{}", label_count);
    label_count += 1;
    output.appendf("  .L{}:\n", pre_loop_label);
    int loop_label_count = 0;
    walk_nodes(nd->do_block.get(), count_labels, loop_label_count);
    auto loop_label = mlog::format("{}", label_count + loop_label_count);
    std::string else_label;
    emitJumpIfNot(JumpIfNot_Ast::make_node(loop_label, nd->cond).get());
    nd->do_block->codegen(*this);
    emitJump(Jump_Ast::make_node(pre_loop_label).get());
    output.appendf("  .L{}:\n", loop_label);
    label_count += 1;
}
void gnu_asm::emitLabel(Label_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitLabel", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitLabel\n");
    label_count += 1;
    output.appendf("  .L{}:\n", nd->label);
}
void gnu_asm::emitJump(Jump_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitJump", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitJump\n");
    output.appendf("    jmp .L{}\n", nd->label);
}
void gnu_asm::emitJumpIfNot(JumpIfNot_Ast* nd) {
    if (DEBUG_NODES) mlog::println(" {}:{}:{}: emitJumpIfNot", nd->loc_start.inputPath, nd->loc_start.line, nd->loc_start.offset);
    if (DEBUG_NODES) output.appendf("    // emitJumpIfNot\n");
    auto cond = nd->condition->codegen(*this);
    assert(cond.asm_mem.type == AsmType::Reg);
    output.appendf("    testb {}, {}\n", cond.asm_mem.reg._8, cond.asm_mem.reg._8);
    output.appendf("    jz .L{}\n", nd->label);
    free_mem(cond);
}
gnu_asm::gnu_asm(Program *prog) : BaseCodegen(prog) {
    AsmInstruction::set_output(&output);
    if (m_program->platform == Platform::Windows) {
        arg_register = {
            Rcx, Rdx, R8, R9
        };
        arg_register_float = {
            Xmm0, Xmm1, Xmm2, Xmm3
        };
    } else if (m_program->platform == Platform::Linux) {
        arg_register = {
            Rdi, Rsi, Rdx, Rcx, R8, R9
        };

        arg_register_float = {
            Xmm0, Xmm1, Xmm2, Xmm3,
            Xmm4, Xmm5, Xmm6, Xmm7
        };
    }
}

void gnu_asm::compileProgram() {
    assert(m_program != nullptr);
    output.append(".section .text\n");
    for (auto& func : m_program->func_storage) {
        if (!func.external && (func.is_used || ctx.lib)) {
            compileFunction(func);
        }
    }
    std::string target = "    movq %rax, %rax";

    size_t pos;
    while ((pos = output.find(target)) != std::string::npos) {
        // erase the line containing it
        size_t lineStart = output.rfind('\n', pos);
        if (lineStart == std::string::npos) lineStart = 0;
        else lineStart++;

        size_t lineEnd = output.find('\n', pos);
        if (lineEnd == std::string::npos) lineEnd = output.size();

        output.erase(lineStart, lineEnd - lineStart + 1);
    }


    output.append(".section .rodata\n");
    for (const auto& var : m_program->var_storage) {
        if (var.type.qualifiers & Qualifier::literal && var.type.info.id == TypeId::String) {
            output.appendf("{}: .string \"{}\"\n", var.name, var.String_val);
            continue;
        }
        if (var.type.qualifiers & Qualifier::literal && var.type.info.id == TypeId::Double) {
            output.appendf("{}: .double {}\n", var.name, var.Double_val);
            continue;
        }
        if (var.type.qualifiers & Qualifier::constant && var.type.qualifiers & Qualifier::global) {
            output.appendf("{}:\n", var.name);
            compileConstant(var);
        }
    }
    if (current_string_count != 0) {
        output.append(".align 8\n");
        output.append(".section .bss\n");
        output.appendf("string_storage: .skip {}\n", current_string_count*MAX_STRING_SIZE);
    }

    output.append(".section .text\n");
    output.append("// Externals\n");
    for (const auto& func : m_program->func_storage) {
        if (func.external && (func.is_used || ctx.lib)) {
            output.appendf(".global {}\n", func.name);
            output.appendf(".extern {}\n", func.link_name);
            if (func.name != func.link_name)
                output.appendf(".set    {}, {}\n", func.name, func.link_name);
            if (!ctx.libs.contains(func.lib))
                ctx.libs.insert(func.lib);
            if (!ctx.search_paths.contains(func.search_path))
                ctx.search_paths.insert(func.search_path);
        }
    }

    std::ofstream outfile(mlog::format("{}.s", (build_path/input_file.stem()).string()));
    outfile << output;
    outfile.flush();
    outfile.close();
}
void gnu_asm::compileConstant(Variable var) {
    if (var.type.info.kind == Kind::Int) {
        if (var.type.info.size == 1)
            output.appendf("    .byte 0x{:x}\n", var.Int_val);
        else if (var.type.info.size == 2)
            output.appendf("    .word 0x{:x}\n", var.Int_val);
        else if (var.type.info.size == 4)
            output.appendf("    .long 0x{:x}\n", var.Int_val);
        else if (var.type.info.size == 8)
            output.appendf("    .quad 0x{:x}\n", var.Int_val);
    }
    if (var.type.info.kind == Kind::Struct) {
        for (auto v2 : var.members) {
            compileConstant(v2);
        }
    }
}
void gnu_asm::compileFunction(Func& func) {
    // if the function doesn't return you make it return 0
    if (DEBUG_NODES) mlog::println("{}:", func.name);
    m_func = &func;
    bool returned = false;
    bool is_member = func.arguments.size() > 0 && func.name.starts_with(func.arguments[0].type.info.name) && func.arguments[0].name == "this";
    auto ret_type = *func.type.func_data->return_type.get();
    if (ret_type.info.kind != Kind::Pointer) {
        if ((m_program->platform == Platform::Windows && ret_type.info.size > 8) ||
            (m_program->platform == Platform::Linux && ret_type.info.size > 16))
        {
            func.stack_size += 8;
            Variable ret = {
                .type = make_ptr(*func.type.func_data->return_type),
                .name = "return register",
                .offset = (int64_t)func.stack_size,
                .size = 8,
            };
            func.arguments.emplace(func.arguments.begin(), ret);
        }
    }

    output.appendf(".global {}\n", func.name);
    output.appendf("{}:\n", func.name);
    function_prologue();
    func.stack_size = ((func.stack_size + 15) & ~15) + 32;
    sub.append(func.stack_size, Rsp);

    if (m_program->platform == Platform::Windows) {
        get_func_args_windows(func);
    } else {
        get_func_args_linux(func);
    }

    func.body->codegen(*this);

    if (!returned) {
        mov.append(0, Rax, 8);
        function_epilogue();
        output.appendf("    ret\n");
    }
}
void gnu_asm::get_func_args_windows(Func& func) {
    size_t temp_float_size = 0;
    Register reg1{};
    Register reg2{};
    size_t current_stack_offset = 32;

    for (int j = 0, i = 0, f = 0; j < func.arguments.size(); i++, j++, f++) {
        auto& arg = func.arguments[j];
        bool is_stack      = i   > arg_register.size()-1;
        bool is_next_stack = i+1 > arg_register.size()-1;
        if (is_stack) {
            reg1 = get_available_int_reg();
            reg2 = get_available_float_reg();
        } else if (is_next_stack) {
            reg1 = arg_register[i];
            reg2 = arg_register_float[f];
        } else {
            reg1 = arg_register[i];
            reg2 = arg_register_float[f];
        }
        if (is_stack) {
            if (arg.type.info.kind == Kind::Float) {
                mov.append(current_stack_offset, Rsp, reg2);
            } else {
                mov.append(current_stack_offset, Rsp, reg1);
            }
            current_stack_offset += std::max(8, (int)arg.size);
        }
        if (is_next_stack) {
            if (arg.size > 8) {
                mov.append(current_stack_offset+8, Rsp, reg2);
                current_stack_offset += 8;
            }
        }
        if (arg.type.info.kind == Kind::Struct) {
            auto strct = Struct::get_from_name(arg.type.info.name, m_program->struct_storage);
            if (arg.deref_count > 0) {
                if (get_ptr_count(arg.type) == arg.deref_count)
                    arg.size = strct.size;
            }
            if (arg.size <= 8) {
                mov_var(reg1, arg);
            } else {
                arg.deref_count = -1;
                mov_var(reg1, arg);
            }
        } else {
            if (arg.type.info.kind == Kind::Float) {
                mov_var(reg2, arg);
            } else {
                mov_var(reg1, arg);
            }
        }
        free_int_reg(reg1);
        free_float_reg(reg2);
    }
}
void gnu_asm::get_func_args_linux(Func& func) {
    size_t f = 0;
    Register reg1;
    Register reg2;
    Register reg3;
    Register reg4;
    size_t current_stack_offset = 0;

    for (int j = 0, i = 0, f = 0; j < func.arguments.size(); i++, j++, f++) {
        auto& arg = func.arguments[j];
        bool is_stack            = i   > arg_register.size()-1;
        bool is_next_stack       = i+1 > arg_register.size()-1;
        bool is_stack_float      = f   > arg_register_float.size()-1;
        bool is_next_stack_float = f+1 > arg_register_float.size()-1;
        if (is_stack) {
            reg1 = get_available_int_reg();
            reg2 = get_available_int_reg();
        } else if (is_next_stack) {
            reg1 = arg_register[i];
            reg2 = get_available_int_reg();
        } else {
            reg1 = arg_register[i];
            reg2 = arg_register[i+1];
        }
        if (is_stack_float) {
            reg3 = get_available_float_reg();
            reg4 = get_available_float_reg();
        } else if (is_next_stack_float) {
            reg3 = arg_register_float[f];
            reg4 = get_available_float_reg();
        } else {
            reg3 = arg_register_float[f];
            reg4 = arg_register_float[f+1];
        }
        if (is_stack) {
            mov.append(current_stack_offset, Rsp, reg1);
            if (arg.size > 8) {
                mov.append(current_stack_offset+8, Rsp, reg2);
            }
            current_stack_offset += std::max(8, (int)arg.size);
        }
        if (is_stack_float) {
            mov.append(current_stack_offset, Rsp, reg3);
            current_stack_offset += std::max(8, (int)arg.size);
        }
        if (is_next_stack) {
            if (arg.size > 8) {
                mov.append(current_stack_offset+8, Rsp, reg2);
                current_stack_offset += 8;
            }
        }
        if (is_next_stack_float) {
            if (arg.size > 8) {
                mov.append(current_stack_offset+8, Rsp, reg4);
                current_stack_offset += 8;
            }
        }
        if (arg.type.info.kind == Kind::Struct) {
            auto strct = Struct::get_from_name(arg.type.info.name, m_program->struct_storage);
            if (arg.deref_count > 0) {
                if (get_ptr_count(arg.type) == arg.deref_count)
                    arg.size = strct.size;
            }
            if (arg.size <= 8) {
                if (strct.is_float_only && arg.type.info.kind != Kind::Pointer) {
                    mov_var(reg3, arg);
                    i--;
                } else {
                    mov_var(reg1, arg);
                    f--;
                }
            } else if (arg.size <= 16) {
                if (strct.is_float_only) {
                    size_t orig_size = arg.size;
                    arg.size = 8;
                    mov_var(reg3, arg);
                    arg.size = orig_size-8;
                    arg.offset -= 8;
                    mov_var(reg4, arg);
                    f++;
                    i--;
                } else {
                    size_t orig_size = arg.size;
                    arg.size = 8;
                    mov_var(reg1, arg);
                    arg.size = orig_size-8;
                    arg.offset -= 8;
                    mov_var(reg2, arg);
                    f--;
                }
            } else {
                output.appendf("    cld\n");
                mov_var(reg1, arg);
                mov.append(reg1, Rsi);
                lea.append(-arg.offset, Rbp, Rdi);
                mov.append(strct.size, Rcx);
                output.append("rep movsb\n");
            }
        } else {
            if (arg.type.info.kind == Kind::Float) {
                mov_var(reg3, arg);
                i--;
            } else {
                f--;
                mov_var(reg1, arg);
            }
        }
        free_int_reg(reg1);
        free_int_reg(reg2);
        free_float_reg(reg3);
        free_float_reg(reg4);
    }
}

void gnu_asm::call_func_windows(Func& func, std::vector<Node> nodes, Memory* ret_mem) {
    size_t temp_float_size = 0;
    Register reg1{};
    Register reg2{};
    size_t current_stack_offset = 32;
    for (size_t i = 0, j = 0; i < nodes.size(); i++, j++) {
        auto arg_mem  = nodes[i]->codegen(*this);
        auto arg_type = nodes[i]->type;
        auto arg_size = arg_type.info.size;
        if (i == 0 && func.type.func_data->return_type->info.size > 8 && ret_mem) {
            *ret_mem = arg_mem;
        }
        if (arg_type.info.kind == Kind::Float && func.c_variadic)
            temp_float_size = 8;
        else if (!func.c_variadic)
            temp_float_size = func.arguments[i].size;
        bool is_stack      = j   > arg_register.size()-1;
        bool is_next_stack = j+1 > arg_register.size()-1;
        if (is_stack) {
            reg1 = get_available_int_reg();
            reg2 = get_available_float_reg();
        } else if (is_next_stack) {
            reg1 = arg_register[j];
            reg2 = arg_register_float[j];
        } else {
            reg1 = arg_register[j];
            reg2 = arg_register_float[j];
        }
        if (arg_type.info.kind == Kind::Struct) {
            auto strct = Struct::get_from_name(arg_type.info.name, m_program->struct_storage);
            if (arg_size <= 8) {
                mov.append(arg_mem, mem_reg(reg1));
            } else {
                assert(arg_type.info.kind == Kind::Pointer);
                mov.append(arg_mem, mem_reg(reg1));
            }
        } else {
            if (arg_type.info.kind == Kind::Float) {
                if (func.c_variadic) {
                    if (arg_size != temp_float_size) {
                        mov.append(arg_mem, mem_reg(reg2));
                        cast_float_size(reg2, arg_size, temp_float_size);
                        mov.append(reg2, reg1);
                    } else {
                        mov.append(arg_mem, mem_reg(reg1));
                    }
                } else {
                    mov.append(arg_mem, mem_reg(reg2));
                    cast_float_size(reg2, arg_size, temp_float_size);
                }
            } else {
                mov.append(arg_mem, mem_reg(reg1));
                if (func.c_variadic) {
                    if (arg_size == 1)
                        output.appendf("    movsbl {}, {}\n", reg1._8, reg1._32);
                    if (arg_size == 2)
                        output.appendf("    movswl {}, {}\n", reg1._16, reg1._32);
                }
            }
        }
        if (is_stack) {
            if (arg_type.info.kind == Kind::Float && !func.c_variadic) {
                cast_float_size(reg2, arg_size, temp_float_size);
                mov.append(reg2, current_stack_offset, Rsp);
            } else {
                mov.append(reg1, current_stack_offset, Rsp);
            }
            current_stack_offset += std::max(8, (int)arg_size);
        }
        if (is_next_stack) {
            if (arg_size > 8) {
                mov.append(reg2, current_stack_offset+8, Rsp);
                current_stack_offset += 8;
            }
        }
        free_int_reg(reg1);
        free_float_reg(reg2);
        free_mem(arg_mem);
    }
    output.appendf("    call {}\n", func.name);
}
void gnu_asm::call_func_linux(Func& func, std::vector<Node> nodes, Memory* ret_mem) {
    size_t f = 0;
    size_t temp_float_size = 0;
    Register reg1;
    Register reg2;
    Register reg3;
    Register reg4;
    size_t current_stack_offset = 0;

    for (size_t i = 0, j = 0; i < nodes.size(); i++, j++, f++) {
        auto arg_mem  = nodes[i]->codegen(*this);
        auto arg_type = nodes[i]->type;
        auto arg_size = arg_type.info.size;
        if (i == 0 && func.type.func_data->return_type->info.size > 16 && ret_mem) {
            *ret_mem = arg_mem;
        }
        if (arg_type.info.kind == Kind::Float && func.c_variadic)
            temp_float_size = 8;
        else if (arg_type.info.kind == Kind::Float && !func.c_variadic)
            temp_float_size = func.arguments[i].size;
        bool is_stack            = j   > arg_register.size()-1;
        bool is_next_stack       = j+1 > arg_register.size()-1;
        bool is_stack_float      = f   > arg_register_float.size()-1;
        bool is_next_stack_float = f+1 > arg_register_float.size()-1;
        if (is_stack) {
            reg1 = get_available_int_reg();
            reg2 = get_available_int_reg();
        } else if (is_next_stack) {
            reg1 = arg_register[j];
            reg2 = get_available_int_reg();
        } else {
            reg1 = arg_register[j];
            reg2 = arg_register[j+1];
        }
        if (is_stack_float) {
            reg3 = get_available_float_reg();
            reg4 = get_available_float_reg();
        } else if (is_next_stack_float) {
            reg3 = arg_register_float[f];
            reg4 = get_available_float_reg();
        } else {
            reg3 = arg_register_float[f];
            reg4 = arg_register_float[f+1];
        }
        if (arg_type.info.kind == Kind::Struct) {
            auto strct = Struct::get_from_name(arg_type.info.name, m_program->struct_storage);
            if (arg_size <= 8) {
                if (strct.is_float_only && arg_type.info.kind != Kind::Pointer) {
                    if (arg_size < func.arguments[i].size) mov.append(0, reg3, 8);
                    mov.append(arg_mem, mem_reg(reg3), arg_size);
                    j--;
                } else {
                    if (arg_size < func.arguments[i].size) mov.append(0, reg1, 8);
                    mov.append(arg_mem, mem_reg(reg1), arg_size);
                    f--;
                }
            } else if (arg_size <= 16) {
                if (strct.is_float_only) {
                    size_t size = arg_type.info.size;
                    if (arg_mem.asm_mem.type == AsmType::TWO_Reg) {
                        movs.append(mem_reg(arg_mem.asm_mem.reg1), mem_reg(reg3), 8);
                        movs.append(mem_reg(arg_mem.asm_mem.reg2), mem_reg(reg4), arg_size - 8);
                    } else {
                        //mlog::println("size {}, kind {}, type {}", arg_size, (int)arg_mem.type.info.kind, (int)arg_mem.asm_mem.type);
                        //exit(1);
                        assert(arg_mem.asm_mem.type == AsmType::Reg);
                        assert(arg_mem.type.info.kind == Kind::Pointer);
                        movs.append(mem_off(0, arg_mem.asm_mem.reg), mem_reg(reg3), 8);
                        movs.append(mem_off(8, arg_mem.asm_mem.reg), mem_reg(reg4), arg_size - 8);
                    }
                } else {
                    Register slots[2] = {Xmm0, Xmm1};
                    AsmInstruction* mov_insts[2] = {&mov, &mov};
                    bool first_xmm = true;
                    size_t current_size = 0;
                    size_t i = 0;
                    for (auto elem : strct.var_storage) {
                        current_size += elem.size;
                        if (current_size <= 8) {
                            if (elem.type.info.kind == Kind::Float) {
                                slots[0] = (slots[0]._64 == Xmm0._64) ? Xmm0 : Rax;
                                mov_insts[0] = (slots[0]._64 == Xmm0._64) ? &movs : &mov;
                            } else {
                                slots[0] = Rax;
                                mov_insts[0] = &mov;
                            }
                            if (slots[0]._64 != Xmm0._64) {
                                first_xmm = false;
                                slots[1] = Xmm0;
                                mov_insts[1] = &movs;
                            }
                        } else {
                            if (elem.type.info.kind == Kind::Float) {
                                if (first_xmm) {
                                    slots[1] = (slots[1]._64 == Xmm1._64) ? Xmm1 : Rax;
                                    mov_insts[1] = (slots[1]._64 == Xmm1._64) ? &movs : &mov;
                                } else {
                                    slots[1] = (slots[1]._64 == Xmm0._64) ? Xmm0 : Rdx;
                                    mov_insts[1] = (slots[1]._64 == Xmm0._64) ? &movs : &mov;
                                }
                            } else {
                                if (first_xmm) {
                                    slots[1] = Rax;
                                    mov_insts[1] = &mov;
                                } else {
                                    slots[1] = Rdx;
                                    mov_insts[1] = &movs;
                                }
                            }
                        }
                    }
                    assert(arg_mem.asm_mem.type == AsmType::Reg);
                    assert(arg_mem.type.info.kind == Kind::Pointer);
                    mov_insts[0]->append(mem_off(0, arg_mem.asm_mem.reg), mem_reg(slots[0]), 8);
                    mov_insts[1]->append(mem_off(8, arg_mem.asm_mem.reg), mem_reg(slots[1]), arg_size - 8);
                }
            } else {
                mlog::println("[name: {}, id: {}, size: {}]", arg_type.info.name, arg_type.info.id, arg_type.info.size);
                assert(arg_type.info.kind == Kind::Pointer);
                mov.append(arg_mem, mem_reg(reg1));
            }
        } else {
            if (arg_type.info.kind == Kind::Float) {
                movs.append(arg_mem, mem_reg(reg3), arg_size);
                cast_float_size(reg3, arg_size, temp_float_size);
                j--;
            } else {
                f--;
                if (!func.c_variadic && arg_size < func.arguments[i].size) mov.append(0, reg1, 8);
                mov.append(arg_mem, mem_reg(reg1), arg_size);
                if (func.c_variadic) {
                    if (arg_size == 1)
                        output.appendf("    movsbl {}, {}\n", reg1._8, reg1._32);
                    if (arg_size == 2)
                        output.appendf("    movswl {}, {}\n", reg1._16, reg1._32);
                }
            }
        }
        if (is_stack) {
            mov.append(reg1, current_stack_offset, Rsp);
            if (arg_size > 8) {
                mov.append(reg2, current_stack_offset+8, Rsp);
            }
            current_stack_offset += std::max(8, (int)arg_size);
        }
        if (is_stack_float) {
            mov.append(reg3, current_stack_offset, Rsp);
            current_stack_offset += std::max(8, (int)arg_size);
        }
        if (is_next_stack) {
            if (arg_size > 8) {
                mov.append(reg2, current_stack_offset+8, Rsp);
                current_stack_offset += 8;
            }
        }
        if (is_next_stack_float) {
            if (arg_size > 8) {
                mov.append(reg4, current_stack_offset+8, Rsp);
                current_stack_offset += 8;
            }
        }
        free_int_reg(reg1);
        free_int_reg(reg2);
        free_float_reg(reg3);
        free_float_reg(reg4);
        free_mem(arg_mem);
    }

    if (func.c_variadic) {
        mov.append(f, Rax);
    }
    output.appendf("    call {}\n", func.name);
}
void gnu_asm::call_func(Func& func, std::vector<Node> args, Memory* ret_mem) {
    //if (args.size() > std::size(arg_register)) TODO("ERROR: stack arguments not implemented");
    if (m_program->platform == Platform::Windows) {
        call_func_windows(func, args, ret_mem);
    } else if (m_program->platform == Platform::Linux) {
        call_func_linux(func, args, ret_mem);
    }
}
Memory gnu_asm::get_member_ptr(Variable var) {
    Variable current = var;
    Variable* parent = var.parent;
    int64_t off = 0;
    Register reg = get_available_int_reg();
    if (parent == nullptr)
        off = current.offset;
    while (parent != nullptr) {
        parent = current.parent;
        if (parent == nullptr) {
            off = current.offset - off;
            break;
        }
        off += current.offset;
        if (parent->type.info.kind != Kind::Pointer) {
        } else {
            //mov_var(*parent->parent, reg);
            mov_member(*parent, reg);
            parent->deref_count = get_ptr_count(parent->type) - 1;
            deref(reg, parent->deref_count);
            return mem_off(off, reg);
        }
        current = *current.parent;
    }
    if (var.deref_count > 0) {
        var.deref_count -= 1;
        mov.append(-off, Rbp, reg);
        deref(reg, var.deref_count);
        return mem_off(0, reg);
    } else {
        free_int_reg(reg);
        return mem_off(-off, Rbp);
    }
}
void gnu_asm::mov_member(Variable src, Register dest) {
    Variable current = src;
    Variable* parent = src.parent;
    size_t off = 0;
    if (parent == nullptr)
        off = current.offset;
    while (parent != nullptr) {
        parent = current.parent;
        if (parent == nullptr) {
            off = current.offset - off;
            break;
        }
        off += current.offset;
        if (parent->type.info.kind != Kind::Pointer) {
        } else {
            auto reg = get_available_int_reg();
            mov_member(*parent, reg);
            parent->deref_count = get_ptr_count(parent->type) - 1;
            deref(reg, parent->deref_count);

            if (src.deref_count == -1) {
                lea.append(off, reg, dest);
            } else {
                if (is_float_reg(dest) && src.type.info.kind != Kind::Struct) {
                    movs.append(off, reg, dest, src.size);
                } else 
                    mov.append(off, reg, dest, src.size);
                if (src.deref_count > 0) {
                    deref(dest, src.deref_count);
                }
            }
            free_int_reg(reg);
            return;
        }
        current = *current.parent;
    }
    if (src.deref_count == -1) {
        lea.append(-off, Rbp, dest);
    } else {
        if (is_float_reg(dest) && src.type.info.kind != Kind::Struct) {
            movs.append(-off, Rbp, dest, src.size);
            if (src.deref_count > 0) {
                deref(dest, src.deref_count);
            }
        } else {
            if (src.size > 8) {
                lea.append(-off, Rbp, dest, 8);
            } else {
                mov.append(-off, Rbp, dest, src.size);
            }
            if (src.deref_count > 0) {
                deref(dest, src.deref_count);
            }
        }
    }
}
void gnu_asm::mov_var(Variable src, Register dest) {
    //std::string_view& reg_name = REG_SIZE(dest, src.size);

    if (src.type.qualifiers & Qualifier::literal && src.type.info.id == TypeId::String)
        lea.append(src.name, Rip, dest);
        //TODO("add lea func");
        //output.appendf("    leaq {}(%rip), {}\n", src.name, reg_name);
    else if (src.type.qualifiers & Qualifier::literal && src.type.info.kind == Kind::Int)
        mov.append(src.Int_val, dest);
    else if (src.type.qualifiers & Qualifier::literal && src.type.info.kind == Kind::Float) {
        //auto reg = get_available_int_reg();
        if (is_float_reg(dest))
            movs.append(src.name, Rip, dest, src.size);
        else
            mov.append(src.name, Rip, dest, src.size);
        //mov.append(src.name, Rip, reg);
        //mov.append(reg, dest);
        //free_int_reg(reg);
    } else if (src.type.qualifiers & Qualifier::global) {
        if (src.deref_count == -1) {
            lea.append(src.name, Rip, dest);
        } else if (src.deref_count > 0) {
            mov.append(src.name, Rip, dest, src.size);
            deref(dest, src.deref_count);
        } else {
            mov.append(src.name, Rip, dest, src.size);
        }
    } else if (src.type.info.kind == Kind::Void)
        mov.append(0, dest);
    else if (src.parent != nullptr) {
        mov_member(src, dest);
    } else if (src.deref_count > 0) {
        mov.append(-src.offset, Rbp, dest, src.size);
        deref(dest, src.deref_count);
    } else if (src.deref_count == -1) {
        lea.append(-src.offset, Rbp, dest);
    } else if (is_float_reg(dest) && src.type.info.kind != Kind::Struct) {
        movs.append(-src.offset, Rbp, dest, src.size);
    } else
        mov.append(-src.offset, Rbp, dest, src.size);
}
void gnu_asm::mov_var(Register src, Variable dest) {
    if (dest.type.qualifiers & Qualifier::constant) {
        TODO("can't move into a constant");
    } else if (dest.type.qualifiers & Qualifier::literal) {
        TODO("can't mov into literals");
    } else if (dest.type.info.kind == Kind::Void) {
        TODO("can't mov into Void");
    } else if (dest.deref_count > 0) {
        Register reg = get_available_int_reg();
        dest.deref_count -= 1;
        mov_var(dest, reg);
        mov.append(src, 0, reg, dest.size);
        free_int_reg(reg);
    } else if (dest.type.qualifiers & Qualifier::global) {
        mov.append(src, dest.name, Rip);
    } else {
        if (dest.parent != nullptr) {
            TODO("mov_member(src, dest)");
        } else {
            if (dest.deref_count > 0) {
                dest.deref_count -= 1;
                mov.append(-dest.offset, Rbp, Rax);
                deref(Rax, dest.deref_count);
                if (is_float_reg(src))
                    movs.append(src, 0, Rax, dest.size);
                else 
                    mov.append(src, 0, Rax, dest.size);
            } else {
                if (is_float_reg(src))
                    movs.append(src, -dest.offset, Rbp, dest.size);
                else 
                    mov.append(src, -dest.offset, Rbp, dest.size);
            }
        }
    }

}
void gnu_asm::mov_var(Variable src, Variable dest) {
    if (dest.type.qualifiers & Qualifier::literal)
        TODO("can't mov into literals");
    if (dest.type.qualifiers & Qualifier::constant)
        TODO("can't move into a constant");

    int64_t src_real_ptr_count = (get_ptr_count(src.type)-src.deref_count);
    int64_t dest_real_ptr_count = (get_ptr_count(dest.type)-dest.deref_count);

    if (src.type.qualifiers & Qualifier::literal && src.type.info.kind == Kind::Int && dest.parent == nullptr) {
        if (dest.type.info.kind == Kind::Struct)
            TODO(mlog::format("can't mov int literal into var of type {}", dest.type.info.name));
        if (dest.type.qualifiers & Qualifier::global)
            mov.append(src.Int_val, dest.name, Rip, dest.size);
        else 
            mov.append(src.Int_val, -dest.offset, Rbp, dest.size);
    } else if (src.type.info.kind == Kind::Struct || dest.type.info.kind == Kind::Struct) {
        if (get_base_type(src.type).info.id != get_base_type(dest.type).info.id)
            TODO(mlog::format("error trying assigning different structers to each other, {} {}", src.type.info.name, dest.type.info.name));
        Struct strct{};
        bool found = false;
        for (const auto& strct_ : m_program->struct_storage) {
            if (strct_.name == get_base_type(src.type).info.name) {
                found = true;
                strct = strct_;
                break;
            }
        }
        if (!found) TODO(mlog::format("struct {} wasn't found", src.type.info.name));
        // TODO: bug found where if you have something like this.color = ... it will be offset(%Rbp) instead of
        //       moving this to to a register and taking offset from it

        if (dest.type.info.kind == Kind::Pointer) {
            auto reg1 = get_available_int_reg();
            auto reg2 = get_available_int_reg();
            
            if (src_real_ptr_count != dest_real_ptr_count)
                TODO(mlog::format("trying to move Variable {} into {}, but kind is not the same", src.name, dest.name));
            if (dest_real_ptr_count == 0) {
                output.appendf("    cld\n");
                dest.deref_count -= 1;
                mov_var(dest, Rdi);

                if (src.type.info.kind == Kind::Pointer) {
                    src.deref_count -= 1;
                    mov_var(src, Rsi);
                } else {
                    lea.append(-src.offset, Rbp, Rsi);
                }

                mov.append(strct.size, Rcx);
                output.appendf("    rep movsb\n");
            } else if (dest_real_ptr_count > 0) {
                mov_var(src, reg1);
                mov_var(reg1, dest);
            } else 
                TODO("trying to store into a non lvalue");
            free_int_reg(reg1);
            free_int_reg(reg2);
        } else {
            output.appendf("    cld\n");
            src.deref_count = get_ptr_count(src.type) - 1;
            dest.deref_count = get_ptr_count(dest.type) - 1;
            mov_var(src, Rsi);
            mov_var(dest, Rdi);
            mov.append(strct.size, Rcx);
            output.appendf("    rep movsb\n");
        }
    } else {
        if (dest.type.info.kind == Kind::Float && dest.type.info.id != src.type.info.id) {
            auto reg = get_available_float_reg();
            mov_var(src, reg);
            cast_float_size(reg, src.size, dest.size);
            mov_var(reg, dest);

            free_float_reg(reg);
        } else if (dest.type.info.kind == Kind::Float && src.type.info.kind == Kind::Float) {
            auto reg = get_available_float_reg();
            mov_var(src, reg);
            mov_var(reg, dest);
            free_float_reg(reg);

        } else {
            auto reg = get_available_int_reg();
            mov_var(src, reg);
            mov_var(reg, dest);
            free_int_reg(reg);
        }
    }
}
void gnu_asm::deref(Register reg, int64_t deref_count) {
    if (deref_count == -1) {
        lea.append(reg, reg);
        return;
    } 
    while (deref_count > 0) {
        mov.append(0, reg, reg);
        deref_count -= 1;
    }
}
void gnu_asm::cast_int_size(Register reg, size_t orig_size, size_t new_size) {
    if (orig_size == new_size) return;
    if (orig_size > new_size)
        output.appendf("    cvtsd2ss {}, {}\n", reg._64, reg._64);
    else if (orig_size < new_size)
        output.appendf("    cvtss2sd {}, {}\n", reg._64, reg._64);
}
void gnu_asm::cast_float_size(Memory mem, size_t orig_size, size_t new_size) {
    if (orig_size == new_size) return;
    if (new_size != 8 && new_size != 4)
        mlog::println(stderr, "[Error] Wrong float size of {} bytes", new_size);
    if (orig_size > new_size) 
        cvtsd2ss.append(mem, mem);
    else if (orig_size < new_size) 
        cvtss2sd.append(mem, mem);
}
void gnu_asm::cast_float_size(Register reg, size_t orig_size, size_t new_size) {
    if (orig_size == new_size) return;
    if (new_size != 8 && new_size != 4)
        mlog::println(stderr, "[Error] Wrong float size of {} bytes", new_size);
    if (orig_size > new_size)
        output.appendf("    cvtsd2ss {}, {}\n", reg._64, reg._64);
    else if (orig_size < new_size)
        output.appendf("    cvtss2sd {}, {}\n", reg._64, reg._64);
}
AsmInstruction& gnu_asm::get_binop(BinOp bin_op, bool is_float) {
    switch (bin_op) {
        case BinOp::ADD:  return !is_float ? add  : adds;
        case BinOp::SUB:  return !is_float ? sub  : subs;
        case BinOp::MUL:  return !is_float ? imul : muls;
        case BinOp::DIV:  return !is_float ? idiv : divs;
        case BinOp::MOD:  return !is_float ? idiv : divs;
        case BinOp::LT:   return !is_float ? cmp  : comis;
        case BinOp::LE:   return !is_float ? cmp  : comis;
        case BinOp::GT:   return !is_float ? cmp  : comis;
        case BinOp::GE:   return !is_float ? cmp  : comis;
        case BinOp::EQ:   return !is_float ? cmp  : comis;
        case BinOp::NE:   return !is_float ? cmp  : comis;
        case BinOp::LAND: return and_;
        case BinOp::LOR:  return or_;
    }
    TODO("unknown binop");
}
AsmInstruction& gnu_asm::get_compare_binop(BinOp bin_op, bool is_float) {
    switch (bin_op) {
        case BinOp::LT:   return !is_float ? setl  : setb;
        case BinOp::LE:   return !is_float ? setle : setbe;
        case BinOp::GT:   return !is_float ? setg  : seta;
        case BinOp::GE:   return !is_float ? setge : setnb;
        case BinOp::EQ:   return sete;
        case BinOp::NE:   return setne;
        default: TODO("unknown compare binop");
    }
    TODO("unknown compare binop");
}
void gnu_asm::function_prologue() {
    output.append("    pushq %rbp\n");
    output.append("    movq %rsp, %rbp\n");
    output.append("    pushq %rbx\n");
    output.append("    pushq %r13\n");
    output.append("    pushq %r14\n");
    output.append("    pushq %r15\n");
}
void gnu_asm::function_epilogue() {
    output.append("    popq %r15\n");
    output.append("    popq %r14\n");
    output.append("    popq %r13\n");
    output.append("    popq %rbx\n");
    output.append("    movq %rbp, %rsp\n");
    output.append("    popq %rbp\n");
}
