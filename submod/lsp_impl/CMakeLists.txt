find_package(lsp 2.0 CONFIG REQUIRED)
find_package(ptx_frontend CONFIG REQUIRED COMPONENTS
    base lexer cst syntax binding semantic resolved_ir ptx_spec
)

set(codegen_source_dir "${PROJECT_SOURCE_DIR}/python/src")
set(codegen_command
    "${CMAKE_COMMAND}" -E env "PYTHONPATH=${codegen_source_dir}"
    "${Python3_EXECUTABLE}" -m plangd.code_gen
)
execute_process(
    COMMAND ${codegen_command} --help
    RESULT_VARIABLE codegen_status
    OUTPUT_QUIET
    ERROR_VARIABLE codegen_error
)
if(NOT codegen_status STREQUAL "0")
    message(FATAL_ERROR
        "Install the generator dependencies with\n"
        "  \"${Python3_EXECUTABLE}\" -m pip install -e \"${PROJECT_SOURCE_DIR}/python\"\n"
        "${codegen_error}"
    )
endif()

file(GLOB_RECURSE ptx_spec_files CONFIGURE_DEPENDS
    "${ptx_frontend_PTX_SPEC_DIR}/*.yaml"
)
list(FILTER ptx_spec_files EXCLUDE REGEX "\\.schema\\.yaml$")
if(NOT ptx_spec_files)
    message(FATAL_ERROR "No PTX instruction YAML found in ${ptx_frontend_PTX_SPEC_DIR}")
endif()
file(GLOB_RECURSE codegen_inputs CONFIGURE_DEPENDS
    "${codegen_source_dir}/plangd/code_gen/*.py"
    "${codegen_source_dir}/plangd/code_gen/*.j2"
)
set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${generated_dir}")
set(instruction_docs_header "${generated_dir}/instruction_docs.gen.hpp")
set(instruction_docs_source "${generated_dir}/instruction_docs.gen.cpp")
set(instruction_modifiers_header "${generated_dir}/instruction_modifiers.gen.hpp")
set(instruction_modifiers_source "${generated_dir}/instruction_modifiers.gen.cpp")
add_custom_command(
    OUTPUT "${instruction_docs_header}" "${instruction_docs_source}"
        "${instruction_modifiers_header}" "${instruction_modifiers_source}"
    COMMAND ${codegen_command} --output "${generated_dir}" ${ptx_spec_files}
    DEPENDS "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/python/pyproject.toml"
        ${codegen_inputs} ${ptx_spec_files}
    VERBATIM
)

add_library(plangd_lsp_impl STATIC
    src/completion.cpp
    src/completion_target.cpp
    src/document_syntax.cpp
    src/documents.cpp
    src/instruction_docs.cpp
    src/server.cpp
    src/symbol_completion.cpp
    src/symbol_rename.cpp
    "${instruction_docs_header}"
    "${instruction_docs_source}"
    "${instruction_modifiers_header}"
    "${instruction_modifiers_source}"
)
add_library(plangd::lsp_impl ALIAS plangd_lsp_impl)
register_headers(plangd_lsp_impl lsp_impl
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${generated_dir}"
)
target_link_libraries(plangd_lsp_impl
    PUBLIC lsp::lsp
    PRIVATE ptx_frontend::base ptx_frontend::lexer ptx_frontend::cst
        ptx_frontend::syntax ptx_frontend::binding ptx_frontend::semantic
        ptx_frontend::resolved_ir
)
