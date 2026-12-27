// Generated from t2launch t2_hook.c by scripts/gen_tribesnext_scripts.py. Do not edit.
// TribesNext's T2CSRI client and server handlers, evaluated at startup (never written
// into game scripts or assets).
#pragma once
namespace won {
inline const char* const kTribesNextClientScript = R"T2CSRI(function t2launch_tnUnlockPoll() {
 if ($T2Launch::TNReady && trim($LoginName) !$= "" && stricmp($T2Launch::TNUsername, $LoginName) != 0) {
  hook_tn_clear(); $T2Launch::TNReady = 0; $T2Launch::TNLastAttempt = "";
 }
 if (!$T2Launch::TNReady && trim($LoginName) !$= "" && $LoginPassword !$= "") {
  %fingerprint = hook_sha1($LoginName @ "\t" @ $LoginPassword);
  if (%fingerprint !$= $T2Launch::TNLastAttempt) {
   $T2Launch::TNLastAttempt = %fingerprint;
   schedule(350, 0, "t2launch_tnTryUnlock", %fingerprint);
  }
 }
 schedule(100, 0, "t2launch_tnUnlockPoll");
}
function t2launch_tnTryUnlock(%fingerprint) {
 if ($T2Launch::TNReady || %fingerprint !$= hook_sha1($LoginName @ "\t" @ $LoginPassword)) return;
 if (hook_tn_unlock($LoginName, $LoginPassword) $= "ok") {
  $T2Launch::TNReady = 1; $T2Launch::TNUsername = $LoginName;
 }
}
function t2launch_tnReject(%message) {
 error(%message); schedule(1000, 0, "disconnect");
}
function t2launch_meshAuthenticatePeer(%peerId) {
 %exchange = mesh_auth_start(%peerId, "tribesnext");
 if (getSubStr(%exchange, 0, 4) $= "ERR:") return %exchange;
 %clientNonce = getField(%exchange, 0); %challengeId = getField(%exchange, 1);
 %serverPeerId = getField(%exchange, 2); %serverNonce = getField(%exchange, 3); %ciphertext = getField(%exchange, 4);
 if (%serverPeerId !$= %peerId || %challengeId $= "" || %ciphertext $= "") return "ERR:invalid_mesh_challenge";
 %proof = mesh_auth_respond(%serverPeerId, %clientNonce, %serverNonce, %ciphertext, "tribesnext");
 if (getSubStr(%proof, 0, 4) $= "ERR:") return %proof;
 %identity = mesh_auth_finish(%challengeId, %proof);
 if (getSubStr(%identity, 0, 4) $= "ERR:") return %identity;
 $T2Launch::MeshAuthUsername = getField(%identity, 0); $T2Launch::MeshAuthGuid = getField(%identity, 1);
 $T2Launch::MeshAuthFingerprint = getField(%identity, 2); $T2Launch::MeshAuthPeer = %peerId;
 return %identity;
}
function clientCmdt2csri_pokeClient(%version) {
 hook_tn_trace("poke");
 if (!$T2Launch::TNReady) { t2launch_tnReject("T2CSRI: use your TribesNext account password in the login screen to unlock the stored key"); return; }
 $T2Launch::TNEncryptedChallenge = "";
 %certLength = hook_tn_certificate_length();
 if (%certLength <= 0 || %certLength > 20000) { t2launch_tnReject("T2CSRI: no account certificate is loaded"); return; }
 echo("T2CSRI: sending existing account certificate");
 for (%i = 0; %i < %certLength; %i += 200) {
  %certChunk = hook_tn_certificate_chunk(%i);
  if (strLen(%certChunk) == 0) { t2launch_tnReject("T2CSRI: certificate chunk was empty"); return; }
  commandToServer('t2csri_sendCertChunk', %certChunk);
 } hook_tn_trace("certificate_sent");
 %address = $T2Launch::TNJoinAddress;
 if (trim(%address) $= "") %address = ServerConnection.getAddress();
 %firstColon = strstr(%address, ":");
 if (%firstColon < 0) { t2launch_tnReject("T2CSRI: invalid game-server address"); return; }
 %afterFirst = getSubStr(%address, %firstColon + 1, strLen(%address));
 %secondColon = strstr(%afterFirst, ":");
 if (%secondColon >= 0) %serverIP = getSubStr(%afterFirst, 0, %secondColon);
 else %serverIP = getSubStr(%address, 0, %firstColon);
 echo("T2CSRI: challenge target IP " @ %serverIP);
 %serverIPHex = hook_tn_ipv4_hex(%serverIP);
 if (strLen(%serverIPHex) != 8) { t2launch_tnReject("T2CSRI: could not encode game-server IPv4 address"); return; }
 hook_tn_ip_trace(%serverIP, %serverIPHex);
 $T2Launch::TNClientChallenge = hook_rand64() @ %serverIPHex;
 schedule(1000, 0, "t2launch_tnSendChallenge");
}
function t2launch_tnSendChallenge() {
 if ($T2Launch::TNClientChallenge !$= "") {
  commandToServer('t2csri_sendChallenge', $T2Launch::TNClientChallenge);
  hook_tn_trace("client_challenge_sent");
  echo("T2CSRI: client challenge sent");
 }
}
function clientCmdt2csri_getChallengeChunk(%chunk) {
 if (strLen($T2Launch::TNEncryptedChallenge) + strLen(%chunk) > 8192) { t2launch_tnReject("T2CSRI: server challenge exceeded the size limit"); return; }
 if ($T2Launch::TNEncryptedChallenge $= "") echo("T2CSRI: received encrypted server challenge");
 hook_tn_trace("challenge_chunk");
 $T2Launch::TNEncryptedChallenge = $T2Launch::TNEncryptedChallenge @ strLwr(%chunk);
}
function clientCmdt2csri_decryptChallenge() {
 hook_tn_trace("decrypt_challenge");
 %decrypted = hook_tn_decrypt($T2Launch::TNEncryptedChallenge);
 %clientLen = strLen($T2Launch::TNClientChallenge);
 if (strLwr(getSubStr(%decrypted, 0, %clientLen)) !$= strLwr($T2Launch::TNClientChallenge)) { t2launch_tnReject("T2CSRI: server challenge did not echo client nonce"); return; }
 %serverChallenge = getSubStr(%decrypted, %clientLen, strLen(%decrypted));
 if (trim(%serverChallenge) $= "") { t2launch_tnReject("T2CSRI: server challenge was empty"); return; }
 schedule(getRandom(128, 512), 0, "t2launch_tnRespond", %serverChallenge);
 $T2Launch::TNEncryptedChallenge = "";
}
function t2launch_tnRespond(%challenge) {
 commandToServer('t2csri_challengeResponse', %challenge);
 hook_tn_trace("response_sent");
}
t2launch_tnUnlockPoll();
)T2CSRI";
inline const char* const kTribesNextServerCoreScript = R"T2CSRI(function t2launch_serverReady() {
 if (isObject(ServerGroup)) return "1";
 return "0";
}
)T2CSRI";
inline const char* const kTribesNextServerScript = R"T2CSRI(function t2launch_tnClientIP(%client) {
 %ip = %client.getAddress();
 %ip = getSubStr(%ip, strstr(%ip, ":") + 1, strlen(%ip));
 return getSubStr(%ip, 0, strstr(%ip, ":"));
}
function t2launch_tnIsHex(%text) {
 %text = strlwr(%text);
 if (strlen(%text) == 0) return 0;
 for (%i = 0; %i < strlen(%text); %i++)
  if (strstr("0123456789abcdef", getSubStr(%text, %i, 1)) < 0) return 0;
 return 1;
}
function t2launch_tnSameLan(%source, %destination) {
 if (getSubStr(%destination, 0, 3) $= "10.") return getSubStr(%source, 0, 3) $= "10.";
 if (getSubStr(%destination, 0, 4) $= "172." && getSubStr(%destination, 4, 2) > 15 && getSubStr(%destination, 4, 2) < 32)
  return getSubStr(%source, 0, 4) $= "172." && getSubStr(%source, 4, 2) > 15 && getSubStr(%source, 4, 2) < 32;
 if (getSubStr(%destination, 0, 8) $= "192.168.") return getSubStr(%source, 0, 8) $= "192.168.";
 if (getSubStr(%destination, 0, 8) $= "169.254.") return getSubStr(%source, 0, 8) $= "169.254.";
 if (getSubStr(%destination, 0, 4) $= "127.") return getSubStr(%source, 0, 4) $= "127.";
 return 0;
}
function t2launch_tnReasonable(%source, %destination) {
 if (%destination $= "") return 0;
 %public = hook_option("server.public_address");
 if (%public !$= "" && %destination $= %public) return 1;
 if ($Host::BindAddress !$= "" && %destination $= $Host::BindAddress) return 1;
 return t2launch_tnSameLan(%source, %destination);
}
function t2launch_tnReject(%client, %reason) {
 echo("T2CSRI: refused " @ %client.getAddress() @ ": " @ %reason);
 %client.setDisconnectReason(%reason);
 %client.delete();
}
function t2launch_tnExpire(%client) {
 if (isObject(%client) && !%client.doneAuthenticating)
  t2launch_tnReject(%client, "This is a TribesNext server. You must install the TribesNext client to play. See www.tribesnext.com for info.");
}
function serverCmdt2csri_sendCertChunk(%client, %chunk) {
 if (%client.doneAuthenticating || !%client.t2launchTNPending) return;
 %client.t2csri_cert = %client.t2csri_cert @ %chunk;
 if (strlen(%client.t2csri_cert) > 20000)
  t2launch_tnReject(%client, "Account certificate too long. Check your account key for corruption.");
}
function serverCmdt2csri_sendChallenge(%client, %clientChallenge) {
 if (%client.doneAuthenticating || !%client.t2launchTNPending || %client.t2csri_serverChallenge !$= "") return;
 %cert = %client.t2csri_cert;
 if (hook_tn_verify_cert(%cert) !$= "1") { t2launch_tnReject(%client, "Invalid account certificate."); return; }
 if (!t2launch_tnIsHex(%clientChallenge) || strlen(%clientChallenge) < 9 || strlen(%clientChallenge) > 64) {
  t2launch_tnReject(%client, "Invalid characters in client challenge."); return;
 }
 %claimed = hook_tn_hex_ipv4(getSubStr(%clientChallenge, strlen(%clientChallenge) - 8, 8));
 %source = t2launch_tnClientIP(%client);
 if (!t2launch_tnReasonable(%source, %claimed)) {
  t2launch_tnReject(%client, "Potential man in the middle attack detected. Your client claims it connected to: " @ %claimed @ ", but the server does not consider this reasonable.");
  return;
 }
 %client.t2csri_clientChallenge = %clientChallenge;
 %client.t2csri_serverChallenge = hook_rand64() @ hook_tn_ipv4_hex(%source);
 %encrypted = hook_rsa_mod_exp(%clientChallenge @ %client.t2csri_serverChallenge, getField(%cert, 2), getField(%cert, 3));
 if (!t2launch_tnIsHex(%encrypted)) { t2launch_tnReject(%client, "The server could not encrypt your challenge."); return; }
 for (%i = 0; %i < strlen(%encrypted); %i += 200)
  commandToClient(%client, 't2csri_getChallengeChunk', getSubStr(%encrypted, %i, 200));
 commandToClient(%client, 't2csri_decryptChallenge');
 %client.t2launchTNAuthInfo = getField(%cert, 0) @ "\t\t0\t" @ getField(%cert, 1) @ "\n0\n";
}
function serverCmdt2csri_challengeResponse(%client, %serverChallenge) {
 if (%client.doneAuthenticating || !%client.t2launchTNPending) return;
 if (%client.t2csri_serverChallenge $= "" || %client.t2csri_serverChallenge !$= %serverChallenge) {
  t2launch_tnReject(%client, "Invalid server challenge. Check your account key for corruption."); return;
 }
 %client.t2launchTNVerified = 1;
 echo("T2CSRI: " @ getField(%client.t2launchTNAuthInfo, 0) @ " (" @ getField(%client.t2launchTNAuthInfo, 3) @ ") authenticated");
 %client.onConnect(%client.tname, %client.trgen, %client.tskin, %client.tvoic, %client.tvopi);
}
package T2LaunchTribesNextServer {
 function GameConnection::onConnect(%client, %name, %raceGender, %skin, %voice, %voicePitch) {
  if (!%client.t2launchTNVerified && !%client.isAIControlled() && getField(%client.getAuthInfo(), 3) <= 0) {
   if (%client.t2launchTNPending) return;
   %client.t2launchTNPending = 1;
   %client.tname = %name; %client.trgen = %raceGender; %client.tskin = %skin;
   %client.tvoic = %voice; %client.tvopi = %voicePitch;
   %client.tterm = schedule(15000, 0, t2launch_tnExpire, %client);
   commandToClient(%client, 't2csri_pokeClient', "T2CSRI 1.1 - 03/18/2009");
   return;
  }
  if (isEventPending(%client.tterm)) cancel(%client.tterm);
  Parent::onConnect(%client, %name, %raceGender, %skin, %voice, %voicePitch);
  %client.doneAuthenticating = 1;
 }
 function GameConnection::onDrop(%client, %reason) {
  if (!isObject(%client) || (%client.t2launchTNPending && !%client.doneAuthenticating)) return;
  Parent::onDrop(%client, %reason);
 }
 function GameConnection::getAuthInfo(%client) {
  if (%client.t2launchTNVerified) return %client.t2launchTNAuthInfo;
  return Parent::getAuthInfo(%client);
 }
};
activatePackage(T2LaunchTribesNextServer);
)T2CSRI";
}  // namespace won
