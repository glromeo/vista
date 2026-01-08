file(READ "${INPUT_FILE}" CONTENT)
string(REPLACE "\\" "\\\\" CONTENT "${CONTENT}")
string(REPLACE "\"" "\\\"" CONTENT "${CONTENT}")
string(REPLACE "\n" "\\n\"\n\"" CONTENT "${CONTENT}")

file(WRITE "${OUTPUT_FILE}"
        "// Auto-generated from interop.js\n"
        "#pragma once\n"
        "\n"
        "namespace Vista {\n"
        "  constexpr const wchar_t* INTEROP_SCRIPT = L\"${CONTENT}\";\n"
        "}\n"
)


