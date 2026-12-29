#include "VRPlayroom.h"

namespace
{
	std::atomic            hasEnteredPlayroom = false;
	REL::Relocation<bool*> isInPlayroom{ REL::Offset(0x2FEB1C0) };
	REL::Relocation<bool*> bLoadVRPlayroom{ REL::Offset(0x1EAC188) };
}

namespace VR
{
	bool IsPlayroomActive()
	{
		if (!REL::Module::IsVR()) {
			return false;
		}
		if (!*bLoadVRPlayroom.get()) {
			// skip VRPlayroom checks if player has bLoadVRPlayroom disabled
			return false;
		}

		// All Quests can start initializing, including VRPlayroomQuest, before VRPlayroomQuest set `isInPlayroom` to true.
		// Therefore, we will track when the player has entered the playroom, to only allow VRPlayroomQuest until that flag is set
		if (!hasEnteredPlayroom && *(isInPlayroom.get())) {
			logger::info("We entered the playroom!");
			hasEnteredPlayroom = true;
		}

		// check if player hasn't entered the playroom yet (only allow VRPlayroomQuest), or has entered the playroom AND is still in there
		if (!hasEnteredPlayroom || (hasEnteredPlayroom && *(isInPlayroom.get()))) {
			return true;
		}

		return false;
	}

	void ResetPlayroomEntered()
	{
		logger::info("We reset the playroom status!");
		hasEnteredPlayroom = false;
	}
}
