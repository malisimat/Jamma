#pragma once

#include <memory>
#include <functional>
#include <optional>
#include <vector>
#include "../base/ActionUndo.h"
#include "../base/ActionSender.h"
#include "../base/ActionReceiver.h"

namespace actions
{
	class ActionUndoHistory
	{
	public:
		ActionUndoHistory();
		~ActionUndoHistory();

	public:
		void Add(std::shared_ptr<base::ActionUndo> action);
		void Clear();
		void Remove(const std::shared_ptr<base::ActionUndo>& action);

		// An asynchronous command must stay on the stack until acknowledged.
		std::shared_ptr<base::ActionUndo> NextUndo() const { return _history.empty() ? nullptr : _history.back(); }
		using Dispatch = std::function<bool(const std::shared_ptr<base::ActionUndo>&)>;
		bool Undo(const Dispatch& dispatch = {});
		bool Redo();

	protected:
		virtual std::optional<std::shared_ptr<base::ActionUndo>> Pop();
		virtual std::optional<std::shared_ptr<base::ActionUndo>> UnPop();

	protected:
		std::vector<std::shared_ptr<base::ActionUndo>> _history;
		std::vector<std::shared_ptr<base::ActionUndo>> _poppedHistory;
	};
}
