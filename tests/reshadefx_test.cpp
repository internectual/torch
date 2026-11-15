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
    // Compute effect: a compute pass with a storage binding and a graphics pass.
    {
        reshadefx::preprocessor cpp;
        cpp.add_macro_definition("BUFFER_WIDTH", "1920");
        cpp.add_macro_definition("BUFFER_HEIGHT", "1080");
        cpp.add_include_path(POSTFX_FIXTURE_DIR);
        assert(cpp.append_file(std::string(POSTFX_FIXTURE_DIR) + "/ComputeTest.fx"));
        std::unique_ptr<reshadefx::codegen> cg(reshadefx::create_codegen_glsl(false, false, false, false, true));
        reshadefx::parser cparser;
        const bool ok = cparser.parse(cpp.output(), cg.get());
        if (!ok) std::fprintf(stderr, "compute parse: %s\n", cparser.errors().c_str());
        assert(ok);
        const auto& m = cg->module();
        assert(m.techniques.size() == 1 && m.techniques[0].passes.size() == 2);
        const auto& pass = m.techniques[0].passes[0];
        assert(!pass.cs_entry_point.empty());
        assert(pass.viewport_width == 240 && pass.viewport_height == 135);
        assert(!pass.storage_bindings.empty() && m.storages.size() == 1);
        std::string cs, e1, e2, e3;
        assert(cg->assemble_code_for_entry_point(pass.cs_entry_point, cs, e1, e2));
        if (getenv("DUMP_GLSL")) std::puts(cs.c_str());
        assert(cs.find("local_size_x") != std::string::npos);
    }
    std::printf("reshadefx OK: %zu bytes of GLSL, %zu uniforms\n", glsl.size(), module.uniforms.size());
    return 0;
}
