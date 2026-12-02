#include "game/spectator_link.h"
#include <cassert>
#include <cstdio>

using namespace SpectatorLink;

int main() {
    Link l;
    l.demo = "my match #1.rec";
    l.timeSeconds = 61.25f;
    const std::string text = format(l);
    assert(text.find("demo=my%20match%20%231.rec") == 0);
    auto back = parse(text);
    assert(back && back->demo == l.demo && back->timeSeconds > 61.1f && !back->hasCamera);

    // Camera round trip, full URL and leading '?' forms, fragment ignored.
    l.hasCamera = true;
    for (int i = 0; i < 6; ++i) l.cam[i] = (float)i + 0.5f;
    auto cam = parse("https://example.org/watch?" + format(l) + "#x");
    assert(cam && cam->hasCamera && cam->cam[5] == 5.5f && cam->demo == l.demo);
    assert(parse("?demo=a.rec&t=60")->timeSeconds == 60.0f);
    assert(parse("demo=a.rec")->timeSeconds == 0.0f);
    assert(parse("demo=a+b.rec")->demo == "a b.rec");

    // Rejections: missing demo, path tricks, bad numbers, bad escapes.
    assert(!parse("t=5"));
    assert(!parse("demo=../secret.rec"));
    assert(!parse("demo=%2E%2E%2Fsecret.rec"));
    assert(!parse("demo=a/b.rec") && !parse("demo=a%5Cb.rec") && !parse("demo=C:x.rec"));
    assert(!parse("demo=%00x.rec"));
    assert(!parse("demo=") && !parse("demo=.") && !parse("demo=.."));
    assert(!parse("demo=a.rec&t=-1") && !parse("demo=a.rec&t=nan") && !parse("demo=a.rec&t=9e9"));
    assert(!parse("demo=a.rec&t=5s"));
    assert(!parse("demo=a%2.rec") && !parse("demo=a%"));
    assert(!parse("demo=a.rec&cam=1,2,3") && !parse("demo=a.rec&cam=1,2,3,4,5,inf"));
    assert(parse("demo=a.rec&unknown=1&t=3")->timeSeconds == 3.0f);
    puts("spectator_link_test: ok");
    return 0;
}
