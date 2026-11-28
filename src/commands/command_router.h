// Chat and engine-event routing.
#pragma once

#include <string>

namespace pet::commands {

// Called from the ProcessEvent detour for every engine event. Returns true when
// the event was a pet command and the caller must therefore *not* forward it to
// the original ProcessEvent -- swallowing it is what stops SCUM's own command
// parser from answering "Unrecognized command" to commands it does not know.
bool HandleEngineEvent(void* object, void* function, void* parameters);

// Parses one chat line and performs the matching action. Returns true when the
// line was a pet command and should be considered consumed.
//
// `speakerChannel` is the object the command RPC was invoked on -- SCUM's
// PlayerRpcChannel instance. It is the only reliable reply route, because the
// controller does not expose it through any getter the mod can guess at.
bool HandleChatLine(void* speakerController, const std::string& text, void* speakerChannel = nullptr);

// One-shot survey of every UFunction object on the server whose name looks chat-
// or command-related. The shipped interception list was a guess and matched
// nothing; this reports the names that actually exist, together with their
// owning class and their RPC flags, so the list can be built from facts.
void LogChatFunctionSurvey();

}  // namespace pet::commands
