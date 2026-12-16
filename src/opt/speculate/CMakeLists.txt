bronze_add_module(opt_speculate
    SOURCES driver.cpp evidence.cpp evidence_prop.cpp evidence_call.cpp policy.cpp context.cpp resume_points.cpp guard_builder.cpp
            prop_shape.cpp shape_sets.cpp prop_read.cpp prop_slot.cpp prop_write.cpp construct.cpp direct_call.cpp method_call.cpp plain_call.cpp
            arith.cpp int_sources.cpp elem.cpp tdz.cpp math_call.cpp atomics_call.cpp array_push.cpp collection_call.cpp loops.cpp evidence_member.cpp member_call.cpp member_data.cpp host_fast_call.cpp number_slots.cpp
            never_entered.cpp optimistic.cpp static_evidence.cpp static_evidence_shapes.cpp static_evidence_classes.cpp static_evidence_plan.cpp static_evidence_proto.cpp static_evidence_returns.cpp
    DEPS il support opt_core spec
)
