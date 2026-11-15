#include "script/render_rules.h"
#include <cassert>
#include <cstdio>
using namespace RenderRules;

static Rule one(const char* line, bool frameOnly = false) {
    Rule r;
    assert(parseLine(line, frameOnly, r) == 1);
    return r;
}
static bool bad(const char* line, bool frameOnly = false) { Rule r; return parseLine(line, frameOnly, r) < 0; }

int main() {
    // Lines taken from t2launch runtime/render-modifiers.*.example.cfg.
    Rule r = one("client connect class:Sky.materialList = \"grid.dml\"");
    assert(r.scope == Scope::Client && r.phase == Phase::Connect && r.classSelector);
    assert(r.selector == "Sky" && r.fieldPattern == "materialList" && r.actions[0].value == "grid.dml");

    r = one("client frame class:Sky.useSkyTextures = 1");
    assert(r.phase == Phase::Frame && r.actions[0].value == "1");

    r = one("client frame class:Sky.materialList = \"*lush*\" ? materialList = \"grid.dml\"");
    assert(r.conditions.size() == 1 && r.conditions[0].op == "=" && r.conditions[0].value == "*lush*");
    assert(r.actions.size() == 1 && r.actions[0].field == "materialList" && r.actions[0].value == "grid.dml");

    r = one("client frame class:Gui*.*position* = \"20 30\"");
    assert(r.selector == "Gui*" && r.fieldPattern == "*position*" && r.actions[0].value == "20 30");

    r = one("client frame navHud.visible = 1 ? position = \"20 30\"");
    assert(!r.classSelector && r.selector == "navHud" && r.conditions[0].field == "visible");

    // Legacy unprefixed form: both/frame.
    r = one("Sky.fogDistance = 150");
    assert(r.scope == Scope::Both && r.phase == Phase::Frame && r.actions[0].value == "150");
    r = one("Sun.ambient = \"0.3 0.3 0.4\"");
    assert(r.actions[0].value == "0.3 0.3 0.4");

    // Multiple conditions and actions; later clauses carry just the field.
    r = one("both frame Player.health < 50 & team = 1 ? energy = 0, visible = 1");
    assert(r.conditions.size() == 2 && r.conditions[1].field == "team" && r.conditions[0].op == "<");
    assert(r.actions.size() == 2);

    // Blank/comment lines are not rules; a lone scope word and bad phase are invalid.
    Rule none;
    assert(parseLine("", false, none) == 0 && parseLine("  # note", false, none) == 0);
    assert(bad("client Sky.fogDistance = 1"));
    assert(bad("client connect"));
    assert(bad("Sky.fogDistance"));
    assert(bad("Sky.9bad = 1"));
    // Object-rules files are frame-only.
    assert(bad("client connect navHud.visible = 1", true));
    assert(!bad("client frame navHud.visible = 1", true));
    // Limits.
    assert(bad("a.b = 1 & c = 1 & d = 1 & e = 1 & f = 1 ? g = 1"));  // 5 conditions
    assert(bad((std::string("a.b = ") + std::string(800, 'x')).c_str()));

    // Matching.
    assert(globMatch("Gui*", "GuiBitmapCtrl") && globMatch("*LUSH*", "lush_day") && globMatch("a?c", "ABC"));
    assert(!globMatch("a?c", "abbc") && !globMatch("Sky", "Skybox"));
    assert(conditionHolds("1", "=", "1.0") && conditionHolds("5", ">=", "5") && !conditionHolds("a", "<", "b"));
    assert(conditionHolds("lush.dml", "=", "*lush*") && conditionHolds("x", "!=", "y"));

    std::vector<Rule> rules; std::vector<int> badLines;
    const int n = parseText("# c\nclient frame a.b = 1\nnonsense\nboth connect c.d = 2\n", false, rules, &badLines);
    assert(n == 1 && rules.size() == 2 && badLines.size() == 1 && badLines[0] == 3 && rules[1].line == 4);
    puts("render_rules_test: ok");
    return 0;
}
