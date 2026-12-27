#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace won::game_mesh {

inline constexpr char Challenge[] = "MeshGameChallengeV1";
inline constexpr char Proof[] = "MeshGameProofV1";
inline constexpr char Admitted[] = "MeshGameAdmittedV1";

inline bool peerField(std::string_view text) {
    return !text.empty() && text.size() <= 128 &&
        text.find_first_not_of("123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz") == text.npos;
}

inline bool nonceField(std::string_view text) {
    return text.size() == 64 && text.find_first_not_of("0123456789abcdef") == text.npos;
}

inline bool base64Field(std::string_view text, size_t max) {
    return !text.empty() && text.size() <= max &&
        text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/") == text.npos;
}

inline std::string transcript(const std::string& server, const std::string& nonce,
                              const std::string& client) {
    return "wonemu-game-connection-v1\n" + server + "\n" + nonce + "\n" + client;
}

inline bool splitIdentity(const std::string& response, std::string& peer, std::string& value) {
    const auto tab = response.find('\t');
    if (tab == response.npos || response.size() > 257) return false;
    peer = response.substr(0, tab);
    value = response.substr(tab + 1);
    return peerField(peer) && base64Field(value, 128);
}

// Validate the chosen server before asking the local key holder to sign.
template<typename Identity, typename Sign>
std::vector<std::string> answer(const std::string& expected, const std::vector<std::string>& args,
                                Identity identity, Sign sign) {
    if (args.size() != 3 || !peerField(expected) || args[1] != expected || !nonceField(args[2]))
        return {};
    std::string client, key, signedBy, signature;
    if (!splitIdentity(identity(), client, key) ||
        !splitIdentity(sign(transcript(expected, args[2], client)), signedBy, signature) ||
        signedBy != client || signature.size() != 86)
        return {};
    return {client, key, signature};
}

inline bool validProof(const std::vector<std::string>& args) {
    return args.size() == 4 && peerField(args[1]) && base64Field(args[2], 128) &&
        args[3].size() == 86 && base64Field(args[3], 86);
}

} // namespace won::game_mesh
