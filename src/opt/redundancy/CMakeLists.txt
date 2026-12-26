bronze_add_module(opt_redundancy
    SOURCES bounds.cpp carry_slots.cpp dead_code.cpp dead_stores.cpp dom_walk.cpp driver.cpp expr_table.cpp fold.cpp index_facts.cpp licence.cpp
            licm.cpp licm_guards.cpp location.cpp masked_bounds.cpp module_alias_info.cpp part_cold.cpp pinned_math.cpp strengthen.cpp tests.cpp thread_jumps.cpp unsigned_index.cpp value_walk.cpp
    DEPS il support opt_core
)
