#pragma once

namespace bvn {
class FlashApi;

// Link just the controller names, without loading a sound library.
void bindLegacyAudioController(int domainId);

// Bind after the mod's exported classes have been associated with SWF symbols.
void bindModAudio(FlashApi& api, int domainId, int movieId);
} // namespace bvn
