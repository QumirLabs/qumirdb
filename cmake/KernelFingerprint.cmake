# cmake -DROOT=<repository> -DSOURCES=<list of files> -DOUTPUT=<.cpp> -P KernelFingerprint.cmake
#
# Defines KernelFingerprint, the SHA-256 of the listed files and of every repository file they
# include. It takes in paths relative to the repository, never absolute ones, so equal sources
# give one fingerprint in every directory. The depfile reruns this when any of the files changes.
cmake_minimum_required(VERSION 3.30)

file(STRINGS ${SOURCES} pending)
set(files)
while(pending)
    list(POP_FRONT pending file)
    if(file IN_LIST files)
        continue()
    endif()
    list(APPEND files ${file})
    cmake_path(GET file PARENT_PATH directory)
    file(STRINGS ${ROOT}/${file} includes REGEX "^[ \t]*#[ \t]*include[ \t]*[<\"]")
    foreach(include IN LISTS includes)
        string(REGEX REPLACE "^[^<\"]*[<\"]([^>\"]+)[>\"].*" "\\1" include "${include}")
        foreach(base . externals/qumir ${directory})
            cmake_path(SET path NORMALIZE "${base}/${include}")
            if(EXISTS ${ROOT}/${path})
                list(APPEND pending ${path})
            endif()
        endforeach()
    endforeach()
endwhile()

list(SORT files)
set(manifest)
foreach(file IN LISTS files)
    file(SHA256 ${ROOT}/${file} hash)
    string(APPEND manifest "${hash} ${file}\n")
endforeach()
string(SHA256 fingerprint "${manifest}")

# Written only when the fingerprint changes, so a touched file recompiles nothing.
file(CONFIGURE OUTPUT ${OUTPUT} CONTENT "namespace NQdb {

extern const char* const KernelFingerprint;
const char* const KernelFingerprint = \"@fingerprint@\";

} // namespace NQdb
" @ONLY)

list(TRANSFORM files PREPEND "${ROOT}/")
set(paths ${OUTPUT}: ${files})
list(TRANSFORM paths REPLACE " " "\\\\ ")
list(JOIN paths " " paths)
file(WRITE ${OUTPUT}.d "${paths}\n")
