# A Rust staticlib bundles all upstream dependencies. Some rust-std releases
# include compiler-rt C objects tagged with the soft-float RISC-V ABI, which
# cannot be linked into ESP-IDF's ilp32f image. Build an rlib instead and pack
# only this crate's native object(s); this no_std component has no Rust crate
# dependencies and its remaining native symbols are resolved by ESP-IDF.

foreach(required INPUT_RLIB OUTPUT_ARCHIVE AR_EXECUTABLE RANLIB_EXECUTABLE)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "pack_ffi_archive.cmake requires ${required}")
    endif()
endforeach()

if(NOT EXISTS "${INPUT_RLIB}")
    message(FATAL_ERROR "Rust rlib was not produced: ${INPUT_RLIB}")
endif()

execute_process(
    COMMAND "${AR_EXECUTABLE}" t "${INPUT_RLIB}"
    RESULT_VARIABLE list_result
    OUTPUT_VARIABLE member_output
    ERROR_VARIABLE list_error
)
if(NOT list_result EQUAL 0)
    message(FATAL_ERROR "Could not inspect Rust rlib: ${list_error}")
endif()

string(REPLACE "\r\n" "\n" member_output "${member_output}")
string(REPLACE "\n" ";" rlib_members "${member_output}")
get_filename_component(output_directory "${OUTPUT_ARCHIVE}" DIRECTORY)
set(extract_directory "${output_directory}/image_ownership_ffi_objects")
file(MAKE_DIRECTORY "${extract_directory}")

set(crate_objects)
foreach(member IN LISTS rlib_members)
    if(member MATCHES "^image_ownership-.*\\.rcgu\\.o$")
        execute_process(
            COMMAND "${AR_EXECUTABLE}" x "${INPUT_RLIB}" "${member}"
            WORKING_DIRECTORY "${extract_directory}"
            RESULT_VARIABLE extract_result
            ERROR_VARIABLE extract_error
        )
        if(NOT extract_result EQUAL 0)
            message(FATAL_ERROR
                    "Could not extract ${member} from Rust rlib: ${extract_error}")
        endif()
        list(APPEND crate_objects "${extract_directory}/${member}")
    endif()
endforeach()

if(NOT crate_objects)
    message(FATAL_ERROR "No image_ownership native objects found in ${INPUT_RLIB}")
endif()

file(REMOVE "${OUTPUT_ARCHIVE}")
execute_process(
    COMMAND "${AR_EXECUTABLE}" qc "${OUTPUT_ARCHIVE}" ${crate_objects}
    RESULT_VARIABLE archive_result
    ERROR_VARIABLE archive_error
)
if(NOT archive_result EQUAL 0)
    message(FATAL_ERROR "Could not create Rust FFI archive: ${archive_error}")
endif()

execute_process(
    COMMAND "${RANLIB_EXECUTABLE}" "${OUTPUT_ARCHIVE}"
    RESULT_VARIABLE ranlib_result
    ERROR_VARIABLE ranlib_error
)
if(NOT ranlib_result EQUAL 0)
    message(FATAL_ERROR "Could not index Rust FFI archive: ${ranlib_error}")
endif()
