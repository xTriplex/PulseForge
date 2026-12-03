#include "TestSupport.h"

#include "Core/Log.h"

void RunSignalRelayMultiplayerTests(TestRunner& Tests);

int main()
{
	PulseForge::Log::Init();
	TestRunner Tests;
	RunSignalRelayMultiplayerTests(Tests);
	return Tests.Finish();
}
