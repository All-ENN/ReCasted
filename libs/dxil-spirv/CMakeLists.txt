# The parts of dxil-spirv (https://github.com/HansKristian-Work/dxil-spirv, 7ce4a2d2aa, MIT) and
# dxbc-spirv (https://github.com/doitsujin/dxbc-spirv, ffb2ce3d07, MIT) that convert DXIL to SPIR-V, unmodified.
add_library(usvk_dxil_spirv STATIC EXCLUDE_FROM_ALL
    bc/context.cpp
    bc/disassembler.cpp
    bc/function.cpp
    bc/instruction.cpp
    bc/metadata.cpp
    bc/module.cpp
    bc/module_dxbc_ir.cpp
    bc/type.cpp
    bc/value.cpp
    cfg_structurizer.cpp
    cfg_structurizer_debug.cpp
    cfg_structurizer_operations.cpp
    cfg_structurizer_passes.cpp
    cfg_structurizer_traversal.cpp
    debug/logging.cpp
    descriptor_qa.cpp
    dxil_converter.cpp
    dxil_parser.cpp
    dxil_spirv_c.cpp
    llvm_bitcode_parser.cpp
    memory_stream.cpp
    node.cpp
    node_pool.cpp
    opcodes/dxil/dxil_ags.cpp
    opcodes/dxil/dxil_arithmetic.cpp
    opcodes/dxil/dxil_buffer.cpp
    opcodes/dxil/dxil_common.cpp
    opcodes/dxil/dxil_compute.cpp
    opcodes/dxil/dxil_geometry.cpp
    opcodes/dxil/dxil_mesh.cpp
    opcodes/dxil/dxil_nvapi.cpp
    opcodes/dxil/dxil_pixel_ops.cpp
    opcodes/dxil/dxil_ray_tracing.cpp
    opcodes/dxil/dxil_resources.cpp
    opcodes/dxil/dxil_sampling.cpp
    opcodes/dxil/dxil_tessellation.cpp
    opcodes/dxil/dxil_waveops.cpp
    opcodes/dxil/dxil_workgraph.cpp
    opcodes/opcodes_dxil_builtins.cpp
    opcodes/opcodes_llvm_builtins.cpp
    spirv_module.cpp
    spirv_module_instrumentation.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_api.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_container.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_converter.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_disasm.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_interface.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_io_map.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_parser.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_registers.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_resources.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_signature.cpp
    subprojects/dxbc-spirv/dxbc/dxbc_types.cpp
    subprojects/dxbc-spirv/ir/ir.cpp
    subprojects/dxbc-spirv/ir/ir_builder.cpp
    subprojects/dxbc-spirv/ir/ir_disasm.cpp
    subprojects/dxbc-spirv/ir/ir_divergence.cpp
    subprojects/dxbc-spirv/ir/ir_dominance.cpp
    subprojects/dxbc-spirv/ir/ir_legalize.cpp
    subprojects/dxbc-spirv/ir/ir_utils.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_arithmetic.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_buffer_indexing.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_buffer_kind.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_cfg_cleanup.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_cfg_convert.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_conditions.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_cse.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_derivative.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_descriptor_indexing.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_eval.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_function.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_lower_consume.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_lower_io.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_lower_min16.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_propagate_resource_types.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_propagate_types.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_remove_unused.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_scalarize.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_scratch.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_ssa.cpp
    subprojects/dxbc-spirv/ir/passes/ir_pass_sync.cpp
    subprojects/dxbc-spirv/util/util_float16.cpp
    subprojects/dxbc-spirv/util/util_log.cpp
    subprojects/dxbc-spirv/util/util_md5.cpp
    subprojects/dxbc-spirv/util/util_swizzle.cpp
    third_party/bc-decoder/llvm_decoder.cpp
    third_party/glslang-spirv/SpvBuilder.cpp
    util/thread_local_allocator.cpp)
target_include_directories(usvk_dxil_spirv PUBLIC . PRIVATE debug util bc subprojects/dxbc-spirv subprojects/dxbc-spirv/ir
    third_party/bc-decoder third_party/glslang-spirv third_party/spirv-headers/include/spirv/unified1)
target_compile_definitions(usvk_dxil_spirv PRIVATE HAVE_LLVMBC AMD_EXTENSIONS DXBC_SPV_ENABLE_SM5)
set_target_properties(usvk_dxil_spirv PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES)
if(MSVC)
    target_compile_definitions(usvk_dxil_spirv PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_compile_options(usvk_dxil_spirv PRIVATE /w)
else()
    target_compile_options(usvk_dxil_spirv PRIVATE -w -fno-exceptions -fno-rtti)
endif()
