#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <tuple>
#include <vector>
#include "CommonTypes.h"
#include "Drawable.h"
#include "Sizeable.h"
#include "Moveable.h"
#include "../graphics/GlDrawContext.h"
#include "../graphics/Image.h"
#include "ActionSender.h"
#include "ActionReceiver.h"

namespace base
{
	// How a layout container should size this element in one axis.
	enum class LayoutSizing : std::uint8_t
	{
		Fixed,  // Use the element's explicit Size; the container does not resize this axis.
		Auto,   // Let the container size this axis to ContentSize().
		Fill    // Stretch to fill remaining space in the container.
	};

	// Horizontal alignment of an element within a layout cell.
	enum class LayoutHAlign : std::uint8_t
	{
		Left,
		Center,
		Right,
		Fill    // Stretch to fill cell width.
	};

	// Vertical alignment of an element within a layout cell.
	enum class LayoutVAlign : std::uint8_t
	{
		Top,
		Center,
		Bottom,
		Fill    // Stretch to fill cell height.
	};

	enum class PointerCursor { Arrow, Move, Horizontal, Vertical, Text };

	class GuiElement;

	class GuiElementParams :
		public DrawableParams,
		public MoveableParams,
		public SizeableParams
	{
	public:
		GuiElementParams() :
			SizeableParams{ { 1u, 1u }, { 0u, 0u } }
		{
		}

		GuiElementParams(unsigned int index,
			DrawableParams drawParams,
			MoveableParams moveParams,
			SizeableParams sizeParams,
			std::string overTexture,
			std::string downTexture,
			std::string outTexture,
			std::vector<GuiElementParams> childParams) :
			DrawableParams(drawParams),
			MoveableParams(moveParams),
			SizeableParams(sizeParams),
			Index(index),
			OverTexture(overTexture),
			DownTexture(downTexture),
			OutTexture(outTexture)
		{
		}

	public:
		bool Rot90 = false;
		bool FlipH = false;
		bool FlipV = false;
		bool GuiPassThrough = true;
		unsigned int Index = 0u;
		std::string OverTexture;
		std::string DownTexture;
		std::string OutTexture;
		std::string TextureShader = "texture";
		float TextureOpacity = 1.0f;
		float CornerRadius = 0.0f;
		glm::vec3 TintColor{ 1.0f, 0.7f, 0.2f };
		LayoutSizing HorizSizing = LayoutSizing::Fixed;
		LayoutSizing VertSizing  = LayoutSizing::Fixed;
	};

	class GuiElement :
		public Drawable, 
		public Sizeable, 
		public Moveable,
		public ActionSender,
		public ActionReceiver
	{
	public:
		GuiElement(GuiElementParams params);

	public:
		enum GuiElementState
		{
			STATE_NORMAL,
			STATE_OVER,
			STATE_DOWN,
			STATE_OUT
		};

		enum EditMode
		{
			EDIT_SELECT,
			EDIT_MUTE
		};

	public:
		virtual ActionDirection Direction() const override { return ACTIONDIR_DUPLEX; }
		virtual void Init();
		virtual void InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void SetSize(utils::Size2d size) override;
		virtual void Draw(DrawContext& ctx) override;
		virtual void Draw3d(base::DrawContext& ctx, unsigned int numInstances, DrawPass pass) override;
		virtual void SetVisible(bool visible);
		virtual void SetEnabled(bool enabled);
		virtual bool Select();
		virtual bool DeSelect();
		virtual void SetPicking3d(bool picking);
		bool IsPicking3d() const noexcept { return _isPicking3d; }
		virtual void SetPickingFromState(EditMode mode, bool flipState);
		virtual void SetStateFromPicking(EditMode mode, bool flipState);
		virtual void SetIndex(unsigned int index);
		unsigned int Index() const;
		virtual std::vector<unsigned int> GlobalId();
		virtual void AddChild(std::shared_ptr<GuiElement> child);
		// Detach a reusable subtree without retiring its bindings or resources.
		void RemoveChild(const std::shared_ptr<GuiElement>& child);
		virtual std::shared_ptr<GuiElement> TryGetChild(unsigned char index);

		virtual actions::ActionResult OnAction(actions::KeyAction action) override;
		virtual actions::ActionResult OnAction(actions::GuiAction action) override;
		virtual actions::ActionResult OnAction(actions::TouchAction action) override;
		virtual actions::ActionResult OnAction(actions::TouchMoveAction action) override;

		virtual utils::Size2d ContentSize() const;
		LayoutSizing GetHorizSizing() const;
		LayoutSizing GetVertSizing() const;

		bool IsVisible() const;
		bool IsEnabled() const;
		bool IsSelected() const;
		GuiElementState GetState() const;
		bool HasFocus() const;
		virtual bool RequestFocus();
		virtual void ClearFocus();
		// True if this element should take keyboard focus when pressed.  Only
		// editing-style controls (text boxes, dropdowns) opt in.
		virtual bool WantsFocusOnPress() const;
		// True while this element owns the keyboard for text entry; lets the scene
		// suppress global shortcuts (Space/Ctrl+Z/Ctrl+S) during editing.
		virtual bool IsTextEditing() const;
		// Top-left position of this element in global (scene overlay) coordinates.
		utils::Position2d GlobalPosition() const;
		bool HitTest(utils::Position2d localPos);
		virtual bool RouteHitTest(utils::Position2d localPos);
		virtual std::shared_ptr<GuiElement> FindTopmostDescendant(utils::Position2d localPos);
		virtual void ApplyHoverPoint(utils::Position2d localPos);
		virtual void ApplyHoverState(bool inside);
		virtual void ApplyExclusiveHoverPoint(utils::Position2d localPos);
		// Clears transient pointer presentation before popup capture.
		virtual void ClearPointerState();
		// Resolve pending edits before hiding a subtree; pointer/capture teardown
		// remains a separate operation so callers can consume its release.
		virtual void FinalizeEdits();
		void _ApplyTextureTint(graphics::GlDrawContext& ctx) const;
		std::vector<actions::JobAction> CommitChanges();
		void SetParent(std::shared_ptr<GuiElement> parent);
		// Serialized job/UI retirement only. Break GUI ownership cycles without
		// clearing children or audio resources retained by callback snapshots.
		void DetachGuiOwnershipForRetirement() noexcept;
		std::shared_ptr<GuiElement> Parent() const;
		actions::TouchAction GlobalToLocal(actions::TouchAction action);
		actions::TouchAction ParentToLocal(actions::TouchAction action);
		actions::TouchMoveAction GlobalToLocal(actions::TouchMoveAction action);
		actions::TouchMoveAction ParentToLocal(actions::TouchMoveAction action);
		utils::Position2d GlobalToLocal(utils::Position2d pos);
		utils::Position2d ParentToLocal(utils::Position2d pos);

		std::shared_ptr<GuiElement> shared_from_this()
		{
			auto self = Actionable::shared_from_this();
			return self ? std::dynamic_pointer_cast<GuiElement>(self) : nullptr;
		}

	protected:
		virtual graphics::Image& _CurrentTexture();
		static graphics::Image& _ResolveStateTexture(GuiElementState state, graphics::Image& normal,
			graphics::Image& over, graphics::Image& down, graphics::Image& out);
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void _ReleaseResources() override;
		virtual void _CommitChanges(std::vector<actions::JobAction>&) {}

		template<typename Child>
		void _CommitStagedChildren(std::vector<std::shared_ptr<Child>>& committed,
			const std::vector<std::shared_ptr<Child>>& staged)
		{
			// Compute both change lists before a child's Init can re-enter its owner.
			std::vector<std::shared_ptr<Child>> toAdd;
			std::vector<std::shared_ptr<Child>> toRemove;
			for (const auto& child : staged)
				if (std::ranges::find(committed, child) == committed.end()) toAdd.push_back(child);
			for (const auto& child : committed)
				if (std::ranges::find(staged, child) == staged.end()) toRemove.push_back(child);

			for (const auto& child : toAdd)
			{
				child->SetParent(GuiElement::shared_from_this());
				child->Init();
				_children.push_back(child);
			}
			_RemoveStagedChildren(toRemove);
			committed = staged;
		}

		// A removal-only publication can commit the render lists first, then
		// update GUI ownership and pick indices once callback admission reopens.
		template<typename Child>
		void _RemoveStagedChildren(const std::vector<std::shared_ptr<Child>>& toRemove)
		{
			for (const auto& child : toRemove)
			{
				if (const auto found = std::find(_children.begin(), _children.end(), child); found != _children.end())
					_children.erase(found);
			}

			for (unsigned int i = 0u; i < _children.size(); ++i)
				_children[i]->SetIndex(i);
		}

		// Owners that publish child render state finish after every child commit.
		virtual void _AfterChildrenCommit() {}
		virtual bool _HitTest(utils::Position2d localPos);
		bool _ChildRectHitTest(utils::Position2d localPos) const;

	protected:
		std::atomic<bool> _changesMade;
		// UI commit context preserves staged-buffer selection after consuming dirty.
		std::atomic<bool> _committingChanges{ false };
		bool _HasUncommittedChanges() const noexcept
		{
			return _changesMade.load(std::memory_order_acquire) ||
				_committingChanges.load(std::memory_order_acquire);
		}
		bool _isVisible;
		bool _isEnabled;
		bool _isSelected;
		bool _isPicking3d;
		bool _hasFocus;
		unsigned int _index;
		GuiElementParams _guiParams;
		GuiElementState _state;
		graphics::Image _texture;
		graphics::Image _overTexture;
		graphics::Image _downTexture;
		graphics::Image _outTexture;
		std::shared_ptr<GuiElement> _parent;
		std::vector<std::shared_ptr<GuiElement>> _children;

	private:
		void _CommitSubtree(std::vector<actions::JobAction>& jobs);
	};
}
