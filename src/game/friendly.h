#pragma once

namespace trinity::game
{
    // Trust Multiplier. PE4014+ scales positive native Greet1, Present2 (gift),
    // FeedVehicle10, FeedFromCampStraw13 and Talk14 (NPC dialogue) gains before
    // transaction commit. Native clamp, replication and actual after-minus-before
    // popup remain native-owned. Quest, knowledge rewards, losses and load/replica
    // copies are excluded. No delayed trust correction or polling fallback.
    //
    // The PE4014 implementation requires both validated typed hooks and the
    // current controlled owner's ServerFriendly component. Missing or ambiguous
    // locators fail closed: there is no post-event polling fallback. Older
    // admitted revisions retain their separate legacy implementation.
    class Friendly
    {
    public:
        // Installs the revision-specific trust hooks. Requires MH_Initialize().
        // PE4014 succeeds only when the full prepare/apply pair is available.
        // Failure is non-fatal to the remainder of the mod.
        static bool Install();
        static void Remove();

        // Legacy derivation/polling. PE4014+ multiplier is purely event-driven.
        static void Tick();

        // PE4014: true only while the validated prepare/apply pair is installed.
        static bool Ready();
    };
}
