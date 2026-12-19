#include "ActionReceiver.h"
#include "../actions/JobAction.h"
#include "../actions/TriggerAction.h"

namespace base
{
	actions::ActionResult ActionReceiver::OnAction(actions::TriggerAction)
	{
		return actions::ActionResult::NoAction();
	}

	actions::ActionResult ActionReceiver::OnAction(actions::JobAction)
	{
		return actions::ActionResult::NoAction();
	}
}
