# dav1d (BSD-2-Clause, VideoLAN): decodes the AV1 files of HD movie replacements (runtime/src/hd_movie.cpp).
# Upstream builds with meson. This compiles the files its src/meson.build lists for the port's targets, x86_64
# (assembly through nasm) and aarch64 (assembly through the C compiler), at 8 and 16 bits per component, and
# writes the config.h / config.asm meson would. Without nasm an x86_64 build uses dav1d's C code alone: correct,
# but several times slower, so configure says so.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/Dav1dPin.cmake")
include(FetchContent)
include(CheckCSourceCompiles)

FetchContent_Declare(dav1d
    URL "https://downloads.videolan.org/pub/videolan/dav1d/${OTHERM_DAV1D_VERSION}/dav1d-${OTHERM_DAV1D_VERSION}.tar.xz"
    URL_HASH SHA256=${OTHERM_DAV1D_SHA256}
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
)
FetchContent_MakeAvailable(dav1d)  # upstream has no CMakeLists.txt: this only unpacks it
set(_dav1d "${dav1d_SOURCE_DIR}")
set(_dav1d_gen "${CMAKE_CURRENT_BINARY_DIR}/dav1d-config")
file(MAKE_DIRECTORY "${_dav1d_gen}")

set(_dav1d_x86 0)
set(_dav1d_a64 0)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$")
    set(_dav1d_x86 1)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(_dav1d_a64 1)
else()
    message(FATAL_ERROR "dav1d: no build for processor ${CMAKE_SYSTEM_PROCESSOR}")
endif()

set(_dav1d_asm 0)
if(_dav1d_x86)
    # tools/fetch-tools.ps1 (Windows) and tools/build-linux.sh (OTHERM_NASM) provide a pinned NASM.
    find_program(OTHERM_NASM NAMES nasm HINTS "${CMAKE_CURRENT_LIST_DIR}/../../toolchain/nasm")
    if(OTHERM_NASM)
        set(_dav1d_asm 1)
    else()
        message(WARNING "dav1d: nasm was not found, so HD movies decode with dav1d's C code alone (several times "
                        "slower). Windows: tools/fetch-tools.ps1; Linux: tools/build-linux.sh builds one.")
    endif()
else()
    enable_language(ASM)
    set(_dav1d_asm 1)
endif()

# --- config.h -------------------------------------------------------------------------------------------------
set(_cfg "/* written by runtime/cmake/Dav1d.cmake */\n")
macro(_dav1d_define name value)
    string(APPEND _cfg "#define ${name} ${value}\n")
endmacro()
_dav1d_define(CONFIG_8BPC 1)
_dav1d_define(CONFIG_16BPC 1)
_dav1d_define(CONFIG_LOG 1)
_dav1d_define(TRIM_DSP_FUNCTIONS 0)
_dav1d_define(HAVE_ASM ${_dav1d_asm})
_dav1d_define(ENDIANNESS_BIG 0)
_dav1d_define(ARCH_X86 ${_dav1d_x86})
_dav1d_define(ARCH_X86_64 ${_dav1d_x86})
_dav1d_define(ARCH_X86_32 0)
_dav1d_define(ARCH_AARCH64 ${_dav1d_a64})
_dav1d_define(ARCH_ARM 0)
foreach(_off PPC64LE RISCV RV32 RV64 LOONGARCH LOONGARCH32 LOONGARCH64)
    _dav1d_define(ARCH_${_off} 0)
endforeach()
_dav1d_define(HAVE_C11_GENERIC 1)
_dav1d_define(HAVE_SYS_TYPES_H 1)
_dav1d_define(HAVE_UNISTD_H 1)
_dav1d_define(HAVE_PTHREAD_NP_H 0)
_dav1d_define(HAVE_PTHREAD_SET_NAME_NP 0)
_dav1d_define(HAVE_ELF_AUX_INFO 0)
if(WIN32)
    _dav1d_define(_WIN32_WINNT 0x0601)
    _dav1d_define(UNICODE 1)
    _dav1d_define(_UNICODE 1)
    _dav1d_define(__USE_MINGW_ANSI_STDIO 1)
    _dav1d_define(_FILE_OFFSET_BITS 64)
    _dav1d_define(HAVE_IO_H 1)
    foreach(_off CLOCK_GETTIME SIGACTION POSIX_MEMALIGN MEMALIGN ALIGNED_ALLOC DLSYM GETAUXVAL
                 PTHREAD_GETAFFINITY_NP PTHREAD_SETAFFINITY_NP PTHREAD_SETNAME_NP)
        _dav1d_define(HAVE_${_off} 0)
    endforeach()
else()
    _dav1d_define(HAVE_IO_H 0)
    _dav1d_define(HAVE_CLOCK_GETTIME 1)
    _dav1d_define(HAVE_SIGACTION 1)
    _dav1d_define(HAVE_POSIX_MEMALIGN 1)
    _dav1d_define(HAVE_ALIGNED_ALLOC 0)
    _dav1d_define(HAVE_DLSYM 1)
    _dav1d_define(HAVE_PTHREAD_SETNAME_NP 1)
    if(APPLE)
        _dav1d_define(HAVE_MEMALIGN 0)
        _dav1d_define(HAVE_GETAUXVAL 0)
        _dav1d_define(HAVE_PTHREAD_GETAFFINITY_NP 0)
        _dav1d_define(HAVE_PTHREAD_SETAFFINITY_NP 0)
        _dav1d_define(PREFIX 1)
    else()  # Linux (glibc) and Android (bionic)
        _dav1d_define(HAVE_MEMALIGN 1)
        _dav1d_define(HAVE_GETAUXVAL 1)
        if(ANDROID)
            _dav1d_define(HAVE_PTHREAD_GETAFFINITY_NP 0)
            _dav1d_define(HAVE_PTHREAD_SETAFFINITY_NP 0)
        else()
            _dav1d_define(HAVE_PTHREAD_GETAFFINITY_NP 1)
            _dav1d_define(HAVE_PTHREAD_SETAFFINITY_NP 1)
        endif()
    endif()
endif()

if(_dav1d_a64)
    # What the assembler accepts, asked the way dav1d's meson.build asks it.
    _dav1d_define(PIC 3)
    _dav1d_define(HAVE_AS_FUNC 0)
    set(_arch "")
    check_c_source_compiles("__asm__ (\".arch armv8-a\");\nint main(void) { return 0; }" OTHERM_DAV1D_AS_ARCH)
    _dav1d_define(HAVE_AS_ARCH_DIRECTIVE $<BOOL:${OTHERM_DAV1D_AS_ARCH}>)
    if(OTHERM_DAV1D_AS_ARCH)
        set(_arch "armv8-a")
        foreach(_level armv8.2-a armv8.4-a armv8.6-a)
            string(MAKE_C_IDENTIFIER "OTHERM_DAV1D_AS_${_level}" _var)
            check_c_source_compiles("__asm__ (\".arch ${_level}\\n\");\nint main(void) { return 0; }" ${_var})
            if(${_var})
                set(_arch "${_level}")
            endif()
        endforeach()
        check_c_source_compiles("__asm__ (\".arch ${_arch}+crc\\n\");\nint main(void) { return 0; }"
                                OTHERM_DAV1D_AS_ARCH_CRC)
        if(OTHERM_DAV1D_AS_ARCH_CRC)
            string(APPEND _arch "+crc")
        endif()
        _dav1d_define(AS_ARCH_LEVEL ${_arch})
    endif()
    set(_ext_dotprod "udot v0.4s, v0.16b, v0.16b")
    set(_ext_i8mm "usdot v0.4s, v0.16b, v0.16b")
    set(_ext_sve "whilelt p0.s, x0, x1")
    set(_ext_sve2 "sqrdmulh z0.s, z0.s, z0.s")
    foreach(_ext dotprod i8mm sve sve2)
        string(TOUPPER "${_ext}" _EXT)
        set(_prefix "")
        if(_arch)
            set(_prefix "\".arch ${_arch}\\n\"")
        endif()
        check_c_source_compiles("__asm__ (${_prefix}\".arch_extension ${_ext}\\n\");\nint main(void) { return 0; }"
                                OTHERM_DAV1D_ARCHEXT_${_EXT})
        set(_code "${_prefix}")
        if(OTHERM_DAV1D_ARCHEXT_${_EXT})
            string(APPEND _code "\".arch_extension ${_ext}\\n\"")
        endif()
        check_c_source_compiles("__asm__ (${_code}\"${_ext_${_ext}}\\n\");\nint main(void) { return 0; }"
                                OTHERM_DAV1D_HAVE_${_EXT})
        _dav1d_define(HAVE_AS_ARCHEXT_${_EXT}_DIRECTIVE $<BOOL:${OTHERM_DAV1D_ARCHEXT_${_EXT}}>)
        _dav1d_define(HAVE_${_EXT} $<BOOL:${OTHERM_DAV1D_HAVE_${_EXT}}>)
    endforeach()
endif()
file(GENERATE OUTPUT "${_dav1d_gen}/config.h" CONTENT "${_cfg}")
file(WRITE "${_dav1d_gen}/vcs_version.h" "/* written by runtime/cmake/Dav1d.cmake */\n#define DAV1D_VERSION \"${OTHERM_DAV1D_VERSION}\"\n")

if(_dav1d_x86 AND _dav1d_asm)
    file(WRITE "${_dav1d_gen}/config.asm"
        "; written by runtime/cmake/Dav1d.cmake\n"
        "%define ARCH_X86_32 0\n%define ARCH_X86_64 1\n%define PIC 1\n%define STACK_ALIGNMENT 16\n"
        "%define FORCE_VEX_ENCODING 0\n%define private_prefix dav1d\n")
    if(APPLE)
        file(APPEND "${_dav1d_gen}/config.asm" "%define PREFIX 1\n")
    endif()
endif()

# --- sources (dav1d's src/meson.build) --------------------------------------------------------------------------
set(_src "${_dav1d}/src")
set(_dav1d_sources)
foreach(_f cdf cpu ctx data decode dequant_tables getbits intra_edge itx_1d lf_mask lib log mem msac obu pal picture
           qm ref refmvs scan tables thread_task warpmv wedge)
    list(APPEND _dav1d_sources "${_src}/${_f}.c")
endforeach()
if(WIN32)
    list(APPEND _dav1d_sources "${_src}/win32/thread.c")
endif()
set(_dav1d_tmpl)
foreach(_f cdef_apply cdef fg_apply filmgrain ipred_prepare ipred itx lf_apply loopfilter looprestoration lr_apply
           mc recon)
    list(APPEND _dav1d_tmpl "${_src}/${_f}_tmpl.c")
endforeach()

if(_dav1d_x86)
    list(APPEND _dav1d_sources "${_src}/x86/cpu.c")
    if(_dav1d_asm)
        set(_asm cpuid msac pal refmvs itx_avx512 cdef_avx2 itx_avx2 cdef_sse itx_sse
                 cdef_avx512 filmgrain_avx512 ipred_avx512 loopfilter_avx512 looprestoration_avx512 mc_avx512
                 filmgrain_avx2 ipred_avx2 loopfilter_avx2 looprestoration_avx2 mc_avx2
                 filmgrain_sse ipred_sse loopfilter_sse looprestoration_sse mc_sse
                 cdef16_avx512 filmgrain16_avx512 ipred16_avx512 itx16_avx512 loopfilter16_avx512
                 looprestoration16_avx512 mc16_avx512 cdef16_avx2 filmgrain16_avx2 ipred16_avx2 itx16_avx2
                 loopfilter16_avx2 looprestoration16_avx2 mc16_avx2 cdef16_sse filmgrain16_sse ipred16_sse itx16_sse
                 loopfilter16_sse looprestoration16_sse mc16_sse)
        # NASM names its input file in the object's symbol table as given, and 2.16 can't remap it: it runs in dav1d's
        # src folder on a relative path, so no build folder (a home folder on Linux) ends up in the program.
        if(WIN32)
            set(_nasm_format win64)
        elseif(APPLE)
            set(_nasm_format macho64)
        else()
            set(_nasm_format elf64)
        endif()
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/dav1d-asm")
        file(GLOB _dav1d_asm_includes "${_src}/x86/*.asm" "${_src}/ext/x86/*.asm")
        foreach(_f ${_asm})
            set(_obj "${CMAKE_CURRENT_BINARY_DIR}/dav1d-asm/${_f}${CMAKE_C_OUTPUT_EXTENSION}")
            add_custom_command(OUTPUT "${_obj}"
                COMMAND "${OTHERM_NASM}" -f ${_nasm_format} -I "${_src}/" -I "${_dav1d_gen}/" -o "${_obj}"
                        "x86/${_f}.asm"
                WORKING_DIRECTORY "${_src}"
                DEPENDS "${_src}/x86/${_f}.asm" "${_dav1d_gen}/config.asm" ${_dav1d_asm_includes}
                COMMENT "Assembling dav1d x86/${_f}.asm"
                VERBATIM)
            list(APPEND _dav1d_sources "${_obj}")
        endforeach()
    endif()
else()
    list(APPEND _dav1d_sources "${_src}/arm/cpu.c")
    foreach(_f itx looprestoration_common msac refmvs cdef filmgrain ipred loopfilter looprestoration mc mc_dotprod
               cdef16 filmgrain16 ipred16 itx16 loopfilter16 looprestoration16 mc16 mc16_sve)
        list(APPEND _dav1d_sources "${_src}/arm/64/${_f}.S")
    endforeach()
endif()

set(_dav1d_includes "${_dav1d_gen}" "${_dav1d}" "${_dav1d}/include/dav1d" "${_dav1d}/include")
set(_dav1d_c_options -w $<$<NOT:$<BOOL:${WIN32}>>:-fPIC>)
set(_dav1d_c_definitions $<$<AND:$<BOOL:${UNIX}>,$<NOT:$<BOOL:${APPLE}>>>:_GNU_SOURCE>)

foreach(_bits 8 16)
    add_library(otherm_dav1d_${_bits} OBJECT ${_dav1d_tmpl})
    target_include_directories(otherm_dav1d_${_bits} PRIVATE ${_dav1d_includes})
    target_compile_definitions(otherm_dav1d_${_bits} PRIVATE BITDEPTH=${_bits} ${_dav1d_c_definitions})
    target_compile_options(otherm_dav1d_${_bits} PRIVATE ${_dav1d_c_options})
    set_target_properties(otherm_dav1d_${_bits} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON UNITY_BUILD OFF)
endforeach()

add_library(otherm_dav1d STATIC ${_dav1d_sources} $<TARGET_OBJECTS:otherm_dav1d_8> $<TARGET_OBJECTS:otherm_dav1d_16>)
add_library(otherm::dav1d ALIAS otherm_dav1d)
target_include_directories(otherm_dav1d PRIVATE ${_dav1d_includes})
target_include_directories(otherm_dav1d SYSTEM PUBLIC "${_dav1d}/include")
target_compile_definitions(otherm_dav1d PRIVATE $<$<COMPILE_LANGUAGE:C>:${_dav1d_c_definitions}>)
target_compile_options(otherm_dav1d PRIVATE
    $<$<COMPILE_LANGUAGE:C>:${_dav1d_c_options}>
    $<$<COMPILE_LANGUAGE:ASM>:-I${_src} -I${_dav1d_gen}>)
set_target_properties(otherm_dav1d PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON UNITY_BUILD OFF)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(otherm_dav1d PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
endif()
message(STATUS "dav1d ${OTHERM_DAV1D_VERSION}: ${CMAKE_SYSTEM_PROCESSOR}, assembly ${_dav1d_asm}")
