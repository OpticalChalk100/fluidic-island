#include "hitodama.hpp"
#include <windows.h>

HitodamaAssistant::HitodamaAssistant() {}
HitodamaAssistant::~HitodamaAssistant() {}

void HitodamaAssistant::SetCallbacks(ActionCb, WakeCb, ContextGetter) {}
void HitodamaAssistant::StartWakeEngine(bool) {}
void HitodamaAssistant::SetWakeWordEnabled(bool) {}
void HitodamaAssistant::Shutdown() {}
void HitodamaAssistant::ToggleListening(const HitodamaContext&) {}
void HitodamaAssistant::SubmitText(const std::wstring&, const HitodamaContext&) {}
void HitodamaAssistant::StopSpeaking() {}
