#ifndef _MV_ANIMATOR_H_
#define _MV_ANIMATOR_H_

#include <vector>

#include "asset/gltf_loader.h"

#include "util/math.h"
#include "util/types.h"

namespace mv
{
	namespace anim
	{
		using namespace types;

		// Plays the clips of one skinned model and keeps the joint palette current.
		//
		// Pure CPU and pure math: sample the channels at the clip time, compose each
		// joint's TRS on top of the rest pose, walk the skeleton parents-first for
		// globals, and fold in the inverse bind. The palette is what a vertex wants
		// to multiply by -- nothing else leaves this class.
		//
		// Two clips can be alive at once: play with a fade duration keeps the old
		// clip sampling on its own clock and blends the two local poses until the
		// fade runs out, so a gait change is a weight shift rather than a teleport.
		//
		// After update, the pose can be bent: solveTwoBoneIK drags a chain's end
		// joint towards a model-space target (feet onto the ground, typically) and
		// rebuilds the globals and the palette itself, so the caller just calls it
		// once per foot and reads the palette as usual.
		class Animator
		{
		public:
			// Points the animator at a model and starts its first clip (if any).
			void bind(const asset::SkinnedModel* model);

			bool isReady() const { return model_ != nullptr && !model_->joints.empty(); }

			// fadeSeconds 0 cuts instantly, anything more crossfades from whatever
			// pose the previous clip is showing at the moment of the call.
			void play(u32 clipIndex, bool loop = true, f32 fadeSeconds = 0.0f);

			u32 clipCount() const { return model_ ? (u32)model_->clips.size() : 0; }

			const char* clipName(u32 index) const
			{
				return model_ && index < model_->clips.size() ? model_->clips[index].name.c_str() : "";
			}

			u32 currentClip() const { return clip_; }

			// Advances the clip time (both clips' times during a fade) and rebuilds
			// the palette.
			void update(f32 deltaSeconds);

			// First joint whose name contains the given substring, -1 when absent.
			// How IK chains are found: a foot is whatever the artist called a foot.
			s32 findJoint(const char* nameSubstring) const;

			// The joint's origin in model space, valid after update.
			math::Vec3 jointPosition(u32 joint) const;

			// Bends upper and mid so that end lands on the target (model space, as
			// close as the chain reaches), keeping the chain's own bend plane.
			// weight 1 pins fully, 0 is a no-op. Rebuilds globals and palette.
			void solveTwoBoneIK(u32 upper, u32 mid, u32 end, const math::Vec3& target, f32 weight);

			// inverseBind * global, one per joint, in joint order 0..N-1.
			const std::vector<math::Mat4>& palette() const { return palette_; }

		private:
			// Advances a clock and samples one clip's channels over the rest pose.
			void samplePose(
				u32 clipIndex, f32 time,
				std::vector<math::Vec3>& translations,
				std::vector<math::Quat>& rotations,
				std::vector<math::Vec3>& scales) const;

			// locals_ -> globals_ -> palette_, parents first.
			void composeGlobals();

		private:
			const asset::SkinnedModel* model_ = nullptr;

			u32 clip_ = 0;
			bool loop_ = true;
			f32 time_ = 0.0f;

			// The clip being faded out, alive while fadeRemaining_ > 0.
			u32 fadeClip_ = 0;
			f32 fadeTime_ = 0.0f;
			f32 fadeRemaining_ = 0.0f;
			f32 fadeDuration_ = 0.0f;

			// Scratch, sized to the skeleton at bind: the sampled local pose, the
			// fading clip's pose, the composed local matrices and the globals.
			std::vector<math::Vec3> translations_;
			std::vector<math::Quat> rotations_;
			std::vector<math::Vec3> scales_;

			std::vector<math::Vec3> fadeTranslations_;
			std::vector<math::Quat> fadeRotations_;
			std::vector<math::Vec3> fadeScales_;

			std::vector<math::Mat4> locals_;
			std::vector<math::Mat4> globals_;

			std::vector<math::Mat4> palette_;
		};
	}
}

#endif
