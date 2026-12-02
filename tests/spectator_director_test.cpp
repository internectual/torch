#include "game/spectator_director.h"
#include <cassert>
#include <cstdio>

using namespace SpectatorDirector;

static Candidate player(int id) { Candidate c; c.id = id; return c; }

int main() {
    // Dead or invalid players score zero; a flag carrier outranks a bystander.
    Candidate dead = player(1); dead.alive = false;
    assert(score(dead) == 0.0f);
    assert(score(player(-1)) == 0.0f);
    Candidate carrier = player(2); carrier.flagCarrier = true;
    assert(score(carrier) > score(player(3)) + 5.0f);

    // Fresh combat beats stale combat, and interest decays to nothing.
    Candidate fresh = player(4); fresh.secondsSinceKill = 0.0f;
    Candidate stale = player(5); stale.secondsSinceKill = 14.0f;
    Candidate gone = player(6); gone.secondsSinceKill = 40.0f;
    assert(score(fresh) > score(stale) && score(stale) > score(gone));
    assert(score(gone) == score(player(7)));

    // Nobody to follow.
    Director d;
    assert(d.update({}, 0.0f) == -1);
    assert(d.update({dead}, 0.0f) == -1);

    // First pick is the best candidate; ties go to the lower id.
    assert(d.update({player(9), player(8)}, 0.0f) == 8);

    // Holds the shot for the minimum time even when someone more interesting appears...
    d.reset();
    assert(d.update({player(1), player(2)}, 0.0f) == 1);
    Candidate mild = player(2); mild.secondsSinceDamage = 0.0f;   // better, but not 2.5x
    assert(d.update({player(1), mild}, 2.0f) == 1);
    // ...cuts once the minimum has passed and the margin is met...
    assert(d.update({player(1), mild}, 7.0f) == 2);
    // ...but a big event preempts after half the minimum.
    d.reset();
    d.update({player(1), player(2)}, 0.0f);
    Candidate flag = player(2); flag.flagCarrier = true;
    assert(d.update({player(1), flag}, 3.5f) == 2);

    // A vanished or dead subject is replaced at once.
    d.reset();
    d.update({player(1), player(2)}, 0.0f);
    assert(d.update({player(2)}, 0.5f) == 2);

    // Maximum shot length forces a new angle; with no one else it stays.
    d.reset();
    d.update({player(1), player(2)}, 0.0f);
    assert(d.update({player(1), player(2)}, 21.0f) == 2);
    d.reset();
    d.update({player(1)}, 0.0f);
    assert(d.update({player(1)}, 30.0f) == 1 && d.shotStart() == 30.0f);

    // A recently shown player is scored lower than an equally interesting fresh one.
    d.reset();
    Candidate p1 = player(1), p3 = player(3);
    p1.nearbyPlayers = 1; p3.nearbyPlayers = 1;        // equal scores, above a plain player
    d.update({p1, player(2)}, 0.0f);                   // shows 1
    d.update({player(1), flag}, 3.5f);                 // preempted by the flag carrier, 1 remembered
    assert(d.current() == 2);
    assert(d.update({p1, p3, player(2)}, 12.0f) == 3); // 1 is on cooldown, so 3 wins the tie

    // Seeking backwards resets timing instead of freezing the shot.
    d.reset();
    d.update({player(1), player(2)}, 100.0f);
    assert(d.update({player(1), mild}, 50.0f) == 1);
    assert(d.shotStart() == 50.0f);
    puts("spectator_director_test: ok");
    return 0;
}
