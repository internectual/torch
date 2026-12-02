// Evaluated in memory at startup (never written into game scripts or assets): fills the login
// dialog from the remembered password when REMEMBER PASSWORD is on. Saving and forgetting happen
// in the WONStartLogin / WONLoginResult natives, once a login actually succeeds.
#pragma once
namespace won {
inline const char* const kCredentialPrefillScript = R"T2CRED(function t2launch_credPrefill() {
 if ($T2Launch::CredPrefilled) return;
 if (!isObject(LoginDlg)) {
  if ($T2Launch::CredPrefillTries++ < 600) schedule(100, 0, "t2launch_credPrefill");
  return;
 }
 $T2Launch::CredPrefilled = 1;
 if (!$pref::RememberPassword || $LoginPassword !$= "") return;
 %name = $LoginName;
 if (trim(%name) $= "") %name = $pref::LastLoginName;
 if (trim(%name) $= "") return;
 %saved = WONSavedPassword(%name);
 if (%saved $= "") return;
 $LoginName = %name;
 $LoginPassword = %saved;
 // A focused edit box does not re-read its variable, and this one has focus as soon as the dialog opens.
 if (isObject(LoginPasswordBox)) LoginPasswordBox.setText(%saved);
}
t2launch_credPrefill();
)T2CRED";
}  // namespace won
