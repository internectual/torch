// GL command stream: wire format round trip for every op, pixel sizes, and the
// GLSL 3.30 -> ES 3.00 translator over every shader torch ships (extracted from the
// sources, so a new shader is covered the day it is added). No GL, no network.
#include "vision/gl_proto.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#ifndef TORCH_SOURCE_DIR
#error TORCH_SOURCE_DIR must be defined
#endif

static int failures = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

using namespace GLS;

static void roundTrip() {
    int tested = 0;
    for (int id = 1; id < 255; ++id) {
        const OpInfo* info = opInfo((uint8_t)id);
        if (!info) continue;
        ++tested;
        Writer w;
        w.op(info->op);
        std::vector<Value> expect;
        int n = 0;
        for (const char* s = info->sig; *s; ++s, ++n) {
            Value v;
            v.kind = *s;
            switch (*s) {
                case 'i': v.i = (n % 2 ? -1 : 1) * (1000 + n * 77); w.i32((int32_t)v.i); break;
                case 'f': v.d = 0.5 + n; w.f32((float)v.d); break;
                case 'd': v.d = 0.25 + n; w.f64(v.d); break;
                case 'b': case 's': v.blob = std::string(10 + n, (char)('a' + n)); w.blob(v.blob.data(), v.blob.size()); break;
                case 'I': v.ids = {1u, 2u, 3000000000u}; w.ids(v.ids.data(), v.ids.size()); break;
            }
            expect.push_back(v);
        }
        // two ops back to back, then the end
        const std::string once = w.buf;
        const std::string twice = once + once;
        Reader r(twice);
        for (int rep = 0; rep < 2; ++rep) {
            const OpInfo* got = nullptr;
            std::vector<Value> args;
            CHECK(decodeOp(r, got, args));
            CHECK(got == info);
            CHECK(args.size() == expect.size());
            for (size_t k = 0; k < args.size() && k < expect.size(); ++k) {
                CHECK(args[k].kind == expect[k].kind);
                CHECK(args[k].i == expect[k].i);
                CHECK(args[k].d == expect[k].d);
                CHECK(args[k].blob == expect[k].blob);
                CHECK(args[k].ids == expect[k].ids);
            }
        }
        const OpInfo* none = nullptr;
        std::vector<Value> rest;
        CHECK(!decodeOp(r, none, rest));
        // every proper prefix of an op is rejected, never read past its end
        for (size_t cut = 1; cut + 1 < once.size() && cut < 40; ++cut) {
            Reader t(once.data(), cut);
            const OpInfo* g = nullptr;
            std::vector<Value> a;
            CHECK(!decodeOp(t, g, a));
        }
    }
    CHECK(tested == 85);
    CHECK(OpDrawArrays == 32 && OpUniform == 80 && OpCanvas == 100 && OpPresent == 101);
    CHECK(!opInfo(OpDrawArraysInstanced)->resource && opInfo(OpVertexAttribDivisor)->resource);
    CHECK(OpSnapshotTexData == 82 && OpSnapshotTexImage2D == 83 && OpSnapshotTexClear == 84);
    CHECK(OpSnapshotTexDrop == 85 && opInfo(OpSnapshotTexDrop)->resource);
    CHECK(std::string(opInfo(OpSnapshotTexDrop)->sig) == "I");
    CHECK(OpCanvas == 100 && OpPresent == 101 && OpSuppress == 102);
    CHECK(opInfo(OpSnapshotTexData)->resource && opInfo(OpSnapshotTexClear)->resource);
    CHECK(std::string(opInfo(OpSnapshotTexImage2D)->sig) == "iiiiiiiiii");
    // unknown id, and absurd lengths
    {
        const char bad[] = {(char)250};
        Reader r(bad, 1);
        const OpInfo* g = nullptr;
        std::vector<Value> a;
        CHECK(!decodeOp(r, g, a));
        Writer w;
        w.op(OpShaderSource);
        w.i32(1);
        w.u32(0xFFFFFFF0u);  // claims a 4 GB string
        Reader r2(w.buf);
        CHECK(!decodeOp(r2, g, a));
    }
    // resource ops are exactly the ones that replay in a resource-only packet
    CHECK(!opInfo(OpDrawArrays)->resource && !opInfo(OpBindTexture)->resource && !opInfo(OpPresent)->resource);
    CHECK(opInfo(OpTexImage2D)->resource && opInfo(OpBufferData)->resource && opInfo(OpUniform)->resource &&
          opInfo(OpVertexAttribPointer)->resource && opInfo(OpFramebufferTexture2D)->resource);
}

static void pixels() {
    CHECK(pixelSize(0x1908, 0x1401) == 4);   // RGBA ubyte
    CHECK(pixelSize(0x1907, 0x1401) == 3);   // RGB ubyte
    CHECK(pixelSize(0x80E1, 0x1401) == 4);   // BGRA ubyte
    CHECK(pixelSize(0x1903, 0x1401) == 1);   // RED
    CHECK(pixelSize(0x1908, 0x1406) == 16);  // RGBA float
    CHECK(pixelSize(0x1902, 0x1406) == 4);   // depth float
    CHECK(pixelSize(0x84F9, 0x84FA) == 4);   // depth-stencil 24_8
    CHECK(pixelSize(0x1907, 0x8363) == 2);   // 565
    CHECK(pixelSize(0x1234, 0x1401) == 0);
}

// Raw string literals in the sources that hold a GLSL 330 shader.
static std::vector<std::string> shadersIn(const std::string& file) {
    std::ifstream f(std::string(TORCH_SOURCE_DIR) + "/" + file);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    std::vector<std::string> out;
    size_t at = 0;
    while ((at = text.find("R\"", at)) != std::string::npos) {
        const size_t open = text.find('(', at);
        if (open == std::string::npos || open - at > 20) { at += 2; continue; }
        const std::string delim = text.substr(at + 2, open - at - 2);
        const std::string closer = ")" + delim + "\"";
        const size_t close = text.find(closer, open);
        if (close == std::string::npos) break;
        const std::string body = text.substr(open + 1, close - open - 1);
        if (body.find("#version 330") != std::string::npos) out.push_back(body);
        at = close + closer.size();
    }
    return out;
}

static void shaders() {
    const char* files[] = {"src/render/shader.cpp", "src/render/projected_shadows.cpp", "src/core/platform.cpp", "src/game/game.cpp",
                           "src/render/terrain.cpp", "src/render/gui_renderer.cpp", "src/render/renderer.cpp",
                           "src/render/modern_ground_cover.cpp"};
    int total = 0;
    for (const char* file : files) {
        for (const std::string& src : shadersIn(file)) {
            ++total;
            const bool frag = src.find("FragColor") != std::string::npos || src.find("out vec4") != std::string::npos;
            const std::string es = toEs300(src, frag);
            CHECK(es.rfind("#version 300 es\n", 0) == 0);
            CHECK(es.find("#version 330") == std::string::npos);
            CHECK(es.find("#extension") == std::string::npos);
            CHECK(es.find("precision highp float;") != std::string::npos);
            CHECK(es.find("void main") != std::string::npos);
            // deterministic
            CHECK(toEs300(src, frag) == es);
            // every line that is not a uniform/layout line survives unchanged, in order
            const std::string body = es.substr(es.find("sampler2DShadow;\n") + 17);
            const size_t eol = src.find('\n', src.find("#version 330"));
            auto keep = [](const std::string& text) {
                std::vector<std::string> out;
                std::stringstream ss(text);
                std::string line;
                while (std::getline(ss, line)) {
                    const size_t f = line.find_first_not_of(" \t");
                    if (f == std::string::npos) { out.push_back(line); continue; }
                    if (line.compare(f, 10, "#extension") == 0 || line.compare(f, 8, "uniform ") == 0 || line.find("layout") != std::string::npos) continue;
                    out.push_back(line);
                }
                return out;
            };
            CHECK(keep(body) == keep(src.substr(eol + 1)));
        }
    }
    printf("translated %d shaders\n", total);
    CHECK(total >= 12);
    // a source without a #version line still gets one
    CHECK(toEs300("void main(){}", false).rfind("#version 300 es", 0) == 0);
    // ES 3.00 forbids uniform initializers and layout(binding)
    {
        const std::string es = toEs300("#version 330 core\nuniform bool uUse = false;\nuniform vec4 uC[2] = vec4[2](vec4(0), vec4(1));\n"
                                       "layout(binding = 0) uniform sampler2D s;\nlayout(binding = 1, std140) uniform B { vec4 v; };\nvoid main(){}\n", true);
        CHECK(es.find("uniform bool uUse;") != std::string::npos);
        CHECK(es.find("uniform vec4 uC[2];") != std::string::npos);
        CHECK(es.find("= false") == std::string::npos && es.find("binding") == std::string::npos);
        CHECK(es.find("uniform sampler2D s;") != std::string::npos);
        CHECK(es.find("layout(std140) uniform B") != std::string::npos);
    }
    // a desktop-only extension line is dropped
    CHECK(toEs300("#version 330 core\n#extension GL_ARB_foo : enable\nvoid main(){}\n", true).find("GL_ARB_foo") == std::string::npos);
}

// --dump-es DIR writes every translated shader (n.vert / n.frag) for a WebGL2 compile check.
static void dumpEs(const std::string& dir) {
    const char* files[] = {"src/render/shader.cpp", "src/render/projected_shadows.cpp", "src/core/platform.cpp", "src/game/game.cpp",
                           "src/render/terrain.cpp", "src/render/gui_renderer.cpp", "src/render/renderer.cpp",
                           "src/render/modern_ground_cover.cpp"};
    int n = 0;
    for (const char* file : files)
        for (const std::string& src : shadersIn(file)) {
            const bool vertex = src.find("gl_Position") != std::string::npos;
            std::ofstream(dir + "/" + std::to_string(n++) + (vertex ? ".vert" : ".frag")) << toEs300(src, !vertex);
        }
    printf("wrote %d shaders to %s\n", n, dir.c_str());
}

int main(int argc, char** argv) {
    if (argc > 2 && std::string(argv[1]) == "--dump-es") { dumpEs(argv[2]); return 0; }
    roundTrip();
    pixels();
    shaders();
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("gl proto: all checks passed\n");
    return 0;
}
