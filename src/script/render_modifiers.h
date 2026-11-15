#pragma once
// Applies render-modifier rule files (datablock/object field replacements),
// the same files and syntax as t2launch's hook. See render_rules.h.
#include "script/render_rules.h"

#include <string>
#include <vector>

class RenderModifiers {
public:
    static RenderModifiers& instance();

    // Call once per frame after scheduled events ran. `dedicated` selects the
    // server scope (a dedicated server) versus the client scope.
    void tick(double now, bool dedicated);

    // Re-read the rule files named by the hook options (or the legacy
    // T2LAUNCH_DATABLOCK_CONFIG environment variable).
    void reload();
    size_t ruleCount() const { return rules_.size(); }

private:
    void apply(RenderRules::Phase phase, bool dedicated);
    std::string connectionContext() const;

    std::vector<RenderRules::Rule> rules_;
    unsigned optionRevision_ = ~0u;
    std::string context_;
    double connectUntil_ = 0, nextConnect_ = 0, lastFrame_ = 0;
};
