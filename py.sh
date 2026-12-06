python3 - << 'EOF'
with open("src_tnc/codegen.tnc", "r") as f:
    s = f.read()

old_str_eq = """            if (node.*.bin_op == .Eq or node.*.bin_op == .Ne) and
                node.*.lhs.*.ty != nullptr and node.*.lhs.*.ty.*.kind == .Str {
                if node.*.bin_op == .Ne {
                    emit(cg, "!");
                }
                emit(cg, "tnc_str_eq(");
                emit_expr(cg, node.*.lhs);
                emit(cg, ", ");
                emit_expr(cg, node.*.rhs);
                emit(cg, ")");
                return;
            }"""

new_str_eq = """            if (node.*.bin_op == .Eq or node.*.bin_op == .Ne) and
                node.*.lhs.*.ty != nullptr and node.*.lhs.*.ty.*.kind == .Str {
                emit(cg, "(");
                if node.*.bin_op == .Ne {
                    emit(cg, "!");
                }
                emit(cg, "tnc_str_eq(");
                emit_expr(cg, node.*.lhs);
                emit(cg, ", ");
                emit_expr(cg, node.*.rhs);
                emit(cg, "))");
                return;
            }"""

assert old_str_eq in s, "old_str_eq not found"
s = s.replace(old_str_eq, new_str_eq, 1)
with open("src_tnc/codegen.tnc", "w") as f:
    f.write(s)
print("Patched tnc_str_eq parens")
EOF
