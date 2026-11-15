// Compiles a ReShade FX effect to GLSL with the vendored reshadefx compiler.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "effect_codegen.hpp"
#include "effect_parser.hpp"
#include "effect_preprocessor.hpp"

int main() {
    reshadefx::preprocessor pp;
    pp.add_macro_definition("BUFFER_WIDTH", "1920");
    pp.add_macro_definition("BUFFER_HEIGHT", "1080");
    pp.add_include_path(POSTFX_FIXTURE_DIR);
    const bool preprocessed = pp.append_file(std::string(POSTFX_FIXTURE_DIR) + "/Tint.fx");
    if (!preprocessed) std::fprintf(stderr, "pp: %s\n", pp.errors().c_str());
    assert(preprocessed);

    std::unique_ptr<reshadefx::codegen> codegen(
        reshadefx::create_codegen_glsl(false, false, false, false, true));
    reshadefx::parser parser;
    const bool compiled = parser.parse(pp.output(), codegen.get());
    if (!compiled) std::fprintf(stderr, "parse: %s\n", parser.errors().c_str());
    assert(compiled);

    const reshadefx::effect_module& module = codegen->module();
    assert(module.techniques.size() == 1);
    assert(module.techniques[0].name == "Tint");
    assert(module.techniques[0].passes.size() == 1);
    bool foundStrength = false;
    for (const auto& u : module.uniforms)
        if (u.name == "Strength") foundStrength = true;
    assert(foundStrength);

    const std::string glsl = codegen->finalize_code();
    assert(glsl.find("#version") != std::string::npos);
    if (getenv("DUMP_GLSL")) std::puts(glsl.c_str());
    std::printf("reshadefx OK: %zu bytes of GLSL, %zu uniforms\n", glsl.size(), module.uniforms.size());
    return 0;
}
