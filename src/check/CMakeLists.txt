bronze_add_module(check
    SOURCES
        static_checker.cpp
        static_checker_math.cpp
        static_checker_domain.cpp
        prove_equiv.cpp
        prove_equiv_report.cpp
        prove_equiv_compare.cpp
        prove_equiv_compare_roots.cpp
        prove_equiv_heap.cpp
        prove_equiv_heap_ops.cpp
        prove_equiv_builtins.cpp
        prove_equiv_float.cpp
        prove_equiv_bitwise.cpp
        prove_equiv_inst_props.cpp
        prove_equiv_inst_env.cpp
        prove_equiv_diamond.cpp
        prove_equiv_calls.cpp
        prove_equiv_calls_scopes.cpp
        prove_equiv_calls_kinds.cpp
        prove_equiv_calls_opaque.cpp
        prove_equiv_globals.cpp
        prove_equiv_seq.cpp
        prove_equiv_seq_ret.cpp
        prove_il_mir_equiv.cpp
        prove_js_il_ast_exec.cpp
        prove_js_il_equiv.cpp
        big_stack.cpp
        prove_loop_induction.cpp
        prove_loop_relational.cpp
        il_interp.cpp
        il_interp_builtins.cpp
        loop_recurrence_synth.cpp
        deterministic_check.cpp
        synth_tests.cpp
        solve_fn.cpp
        solve_fn_ext.cpp
        il_to_js.cpp
        aot_roundtrip.cpp
        cegis_optimize.cpp
        cegis_dag_enum.cpp
        cegis_superopt.cpp
        js_source_rewriter.cpp
        js_rewrite_ast.cpp
        js_rewrite_passes.cpp
        js_subexpr_superopt.cpp
        fuzz_fn.cpp
        prove_fn.cpp
        layout_solver.cpp
        package_audit.cpp
        package_audit_meta.cpp
    DEPS abi ast il lower modules opt_core opt_inline opt_pipeline opt_redundancy support types
    TEST_SOURCES
        check_foundation_tests.cpp
        check_foundation_equiv_tests.cpp
        check_foundation_advanced_tests.cpp
        il_verifier_tests.cpp
        js_il_and_audit_tests.cpp
        opt_diff_tests.cpp
        solve_guard_tests.cpp
)

if(DEFINED BRASS_ROOT AND EXISTS "${BRASS_ROOT}/include")
    target_include_directories(bronze_check PUBLIC "${BRASS_ROOT}/include" "${BRASS_ROOT}/src")
endif()
if(TARGET brass)
    target_link_libraries(bronze_check PUBLIC brass)
endif()
