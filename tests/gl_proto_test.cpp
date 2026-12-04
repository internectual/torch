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
    CHECK(tested == 79);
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
                           "src/render/terrain.cpp", "src/render/gui_renderer.cpp", "src/render/renderer.cpp"};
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
            // nothing but the header and the removed lines changed
            const std::string body = es.substr(es.find("sampler2DShadow;\n") + 17);
            const size_t eol = src.find('\n', src.find("#version 330"));
            std::string expectBody = src.substr(eol + 1);
            expectBody = std::regex_replace(expectBody, std::regex("[ \t]*#extension[^\n]*\n"), "");
            if (expectBody.empty() || expectBody.back() != '\n') expectBody += '\n';  // the translator ends every line
            CHECK(body == expectBody);
        }
    }
    printf("translated %d shaders\n", total);
    CHECK(total >= 12);
    // a source without a #version line still gets one
    CHECK(toEs300("void main(){}", false).rfind("#version 300 es", 0) == 0);
    // a desktop-only extension line is dropped
    CHECK(toEs300("#version 330 core\n#extension GL_ARB_foo : enable\nvoid main(){}\n", true).find("GL_ARB_foo") == std::string::npos);
}

int main() {
    roundTrip();
    pixels();
    shaders();
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("gl proto: all checks passed\n");
    return 0;
}
