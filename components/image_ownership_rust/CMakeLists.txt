idf_component_register(INCLUDE_DIRS "include")

find_program(CARGO_EXECUTABLE cargo REQUIRED)

set(RUST_TARGET "riscv32imafc-unknown-none-elf" CACHE STRING
    "Rust target used for the ESP32-P4 image ownership component")
set(RUST_TARGET_DIR "${CMAKE_BINARY_DIR}/rust-target/image_ownership")
set(RUST_RLIB
    "${RUST_TARGET_DIR}/${RUST_TARGET}/release/libimage_ownership.rlib")
set(RUST_LIBRARY
    "${RUST_TARGET_DIR}/${RUST_TARGET}/release/libimage_ownership_ffi.a")

file(GLOB_RECURSE RUST_SOURCES CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_LIST_DIR}/src/*.rs")

add_custom_command(
    OUTPUT "${RUST_LIBRARY}"
    COMMAND "${CMAKE_COMMAND}" -E env
            "CARGO_TARGET_DIR=${RUST_TARGET_DIR}"
            "${CARGO_EXECUTABLE}" build
            --manifest-path "${CMAKE_CURRENT_LIST_DIR}/Cargo.toml"
            --target "${RUST_TARGET}"
            --release
            --locked
    COMMAND "${CMAKE_COMMAND}"
            "-DINPUT_RLIB=${RUST_RLIB}"
            "-DOUTPUT_ARCHIVE=${RUST_LIBRARY}"
            "-DAR_EXECUTABLE=${CMAKE_AR}"
            "-DRANLIB_EXECUTABLE=${CMAKE_RANLIB}"
            -P "${CMAKE_CURRENT_LIST_DIR}/cmake/pack_ffi_archive.cmake"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/Cargo.toml"
            "${CMAKE_CURRENT_LIST_DIR}/Cargo.lock"
            "${CMAKE_CURRENT_LIST_DIR}/cmake/pack_ffi_archive.cmake"
            ${RUST_SOURCES}
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
    COMMENT "Building Rust image ownership state machine"
    VERBATIM
)

add_custom_target(image_ownership_rust_build DEPENDS "${RUST_LIBRARY}")
add_library(image_ownership_rust_archive STATIC IMPORTED GLOBAL)
set_property(TARGET image_ownership_rust_archive PROPERTY
             IMPORTED_LOCATION "${RUST_LIBRARY}")
add_dependencies(image_ownership_rust_archive image_ownership_rust_build)
add_dependencies(${COMPONENT_LIB} image_ownership_rust_build)
target_link_libraries(${COMPONENT_LIB} INTERFACE image_ownership_rust_archive)
