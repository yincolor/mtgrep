# Generate a C header embedding docs/mtgrep.1 and the completion scripts.
# Invoked as: cmake -DROOT=<source dir> -DOUTPUT=<header> -P EmbedFiles.cmake
if(NOT DEFINED ROOT OR NOT DEFINED OUTPUT)
    message(FATAL_ERROR "ROOT and OUTPUT are required")
endif()

file(WRITE "${OUTPUT}" "/* Generated from docs/mtgrep.1 and completions/; do not edit. */\n")

function(mtgrep_embed_file var relpath)
    file(READ "${ROOT}/${relpath}" _content)
    string(REPLACE "\\" "\\\\" _content "${_content}")
    string(REPLACE "\"" "\\\"" _content "${_content}")
    string(REPLACE "\r" "\\r" _content "${_content}")
    string(REPLACE "\n" "\\n\"\n\"" _content "${_content}")
    file(APPEND "${OUTPUT}"
        "static const char ${var}[] =\n\"${_content}\";\n")
endfunction()

mtgrep_embed_file(MTGREP_MAN_PAGE "docs/mtgrep.1")
mtgrep_embed_file(MTGREP_COMPLETION_BASH "completions/mtgrep.bash")
mtgrep_embed_file(MTGREP_COMPLETION_ZSH "completions/_mtgrep")
mtgrep_embed_file(MTGREP_COMPLETION_FISH "completions/mtgrep.fish")
