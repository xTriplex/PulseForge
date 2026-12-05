#include "TestEngineSupport.h"

void RunScriptRuntimeTests(TestRunner& Tests);
void RunPlayerSessionTests(TestRunner& Tests);
void RunGameplayInputTests(TestRunner& Tests);
void RunGameplayInputLifecycleTests(TestRunner& Tests);
void RunGameplayInputStoreTests(TestRunner& Tests);
void RunBlueprintProgramTests(TestRunner& Tests);
void RunBlueprintSceneRuntimeTests(TestRunner& Tests);
void RunSignalRelaySourceProjectTests(TestRunner& Tests);
void RunPatternRelaySourceProjectTests(TestRunner& Tests);
void RunSignalRelayCookedPlayerTests(TestRunner& Tests);

int main(int Argc, char** Argv)
{
	PulseForge::Log::Init();
	TestRunner Tests;
	if (Argc == 2 && std::string_view(Argv[1]) == "--signal-relay-only")
	{
		RunSignalRelaySourceProjectTests(Tests);
		RunSignalRelayCookedPlayerTests(Tests);
		return Tests.Finish();
	}
	if (Argc == 2 && std::string_view(Argv[1]) == "--pattern-relay-only")
	{
		RunPatternRelaySourceProjectTests(Tests);
		return Tests.Finish();
	}

	RunScriptRuntimeTests(Tests);
	RunPlayerSessionTests(Tests);
	RunGameplayInputTests(Tests);
	RunGameplayInputLifecycleTests(Tests);
	RunGameplayInputStoreTests(Tests);
	RunBlueprintProgramTests(Tests);
	RunBlueprintSceneRuntimeTests(Tests);
	RunSignalRelayCookedPlayerTests(Tests);
	return Tests.Finish();
}
