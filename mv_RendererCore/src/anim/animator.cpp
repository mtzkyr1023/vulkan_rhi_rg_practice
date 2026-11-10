#include "anim/animator.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mv::anim
{
	namespace
	{
		math::Mat4 translationMat(const math::Vec3& t)
		{
			math::Mat4 r = math::Mat4::identity();
			r.m[12] = t.x;
			r.m[13] = t.y;
			r.m[14] = t.z;
			return r;
		}

		math::Quat quatFromAxisAngle(const math::Vec3& axis, f32 angle)
		{
			const f32 half = angle * 0.5f;
			const f32 s = std::sin(half);
			return { axis.x * s, axis.y * s, axis.z * s, std::cos(half) };
		}

		// The rotation taking direction u onto direction v, both unit length.
		math::Mat4 fromToRotation(const math::Vec3& u, const math::Vec3& v)
		{
			const f32 c = std::clamp(math::dot(u, v), -1.0f, 1.0f);

			math::Vec3 axis = math::cross(u, v);
			const f32 axisLength = std::sqrt(math::dot(axis, axis));

			if (axisLength < 1e-6f)
			{
				if (c > 0.0f)
					return math::Mat4::identity();

				// Opposite directions: any perpendicular axis does.
				math::Vec3 side = std::fabs(u.x) < 0.9f
					? math::Vec3{ 1.0f, 0.0f, 0.0f }
					: math::Vec3{ 0.0f, 1.0f, 0.0f };
				axis = math::normalize(math::cross(u, side));

				return math::matFromQuat(quatFromAxisAngle(axis, 3.14159265f));
			}

			axis = axis * (1.0f / axisLength);

			return math::matFromQuat(quatFromAxisAngle(axis, std::atan2(axisLength, c)));
		}

		// Rotation about a model-space point, in the row-vector convention.
		math::Mat4 rotationAboutPoint(const math::Mat4& rotation, const math::Vec3& point)
		{
			return translationMat({ -point.x, -point.y, -point.z }) * rotation * translationMat(point);
		}
	}

	void Animator::bind(const asset::SkinnedModel* model)
	{
		model_ = model;
		clip_ = 0;
		time_ = 0.0f;
		fadeRemaining_ = 0.0f;

		const size_t joints = model_ ? model_->joints.size() : 0;

		translations_.resize(joints);
		rotations_.resize(joints);
		scales_.resize(joints);
		fadeTranslations_.resize(joints);
		fadeRotations_.resize(joints);
		fadeScales_.resize(joints);
		locals_.resize(joints);
		globals_.resize(joints);
		palette_.assign(joints, math::Mat4::identity());

		update(0.0f);
	}

	void Animator::play(u32 clipIndex, bool loop, f32 fadeSeconds)
	{
		if (model_ == nullptr || clipIndex >= model_->clips.size())
			return;

		if (fadeSeconds > 0.0f && clipIndex != clip_)
		{
			// The old clip keeps its clock and fades out from wherever it stands.
			fadeClip_ = clip_;
			fadeTime_ = time_;
			fadeDuration_ = fadeSeconds;
			fadeRemaining_ = fadeSeconds;
		}
		else
		{
			fadeRemaining_ = 0.0f;
		}

		clip_ = clipIndex;
		loop_ = loop;
		time_ = 0.0f;
	}

	void Animator::samplePose(
		u32 clipIndex, f32 time,
		std::vector<math::Vec3>& translations,
		std::vector<math::Quat>& rotations,
		std::vector<math::Vec3>& scales) const
	{
		// The rest pose first: a channel only overwrites what it animates, and a
		// joint no channel mentions must still stand where the file put it.
		for (size_t j = 0; j < model_->joints.size(); j++)
		{
			translations[j] = model_->joints[j].baseTranslation;
			rotations[j] = model_->joints[j].baseRotation;
			scales[j] = model_->joints[j].baseScale;
		}

		if (clipIndex >= model_->clips.size())
			return;

		const asset::AnimClip& clip = model_->clips[clipIndex];

		for (const asset::AnimChannel& channel : clip.channels)
		{
			if (channel.times.empty())
				continue;

			// The keyframe pair around the current time, clamped at both ends.
			const auto after = std::upper_bound(channel.times.begin(), channel.times.end(), time);

			const size_t next = (size_t)(after - channel.times.begin());
			const size_t base = next > 0 ? next - 1 : 0;
			const size_t ahead = (std::min)(next, channel.times.size() - 1);

			f32 blend = 0.0f;

			if (ahead > base)
			{
				const f32 span = channel.times[ahead] - channel.times[base];
				blend = span > 0.0f ? (time - channel.times[base]) / span : 0.0f;
			}

			const u32 stride = channel.path == asset::EAnimPath::eRotation ? 4 : 3;
			const f32* a = &channel.values[base * stride];
			const f32* b = &channel.values[ahead * stride];

			switch (channel.path)
			{
			case asset::EAnimPath::eTranslation:
				translations[channel.joint] = {
					a[0] + (b[0] - a[0]) * blend,
					a[1] + (b[1] - a[1]) * blend,
					a[2] + (b[2] - a[2]) * blend };
				break;

			case asset::EAnimPath::eRotation:
				rotations[channel.joint] = math::nlerp(
					{ a[0], a[1], a[2], a[3] },
					{ b[0], b[1], b[2], b[3] },
					blend);
				break;

			case asset::EAnimPath::eScale:
				scales[channel.joint] = {
					a[0] + (b[0] - a[0]) * blend,
					a[1] + (b[1] - a[1]) * blend,
					a[2] + (b[2] - a[2]) * blend };
				break;
			}
		}
	}

	void Animator::composeGlobals()
	{
		// Locals to globals, parents first -- which is exactly what jointOrder
		// holds. Row-vector: the local applies before the parent.
		for (const u32 j : model_->jointOrder)
		{
			const s32 parent = model_->joints[j].parent;

			globals_[j] = parent >= 0 ? locals_[j] * globals_[parent] : locals_[j];
		}

		// What the vertex shader multiplies by: out of bind pose, into the
		// animated one, in a single matrix per joint.
		for (size_t j = 0; j < model_->joints.size(); j++)
		{
			palette_[j] = model_->joints[j].inverseBind * globals_[j];
		}
	}

	void Animator::update(f32 deltaSeconds)
	{
		if (!isReady())
			return;

		time_ += deltaSeconds;

		if (clip_ < model_->clips.size())
		{
			const f32 duration = model_->clips[clip_].duration;

			if (duration > 0.0f)
			{
				if (loop_)
					time_ = std::fmod(time_, duration);
				else
					time_ = (std::min)(time_, duration);
			}
		}

		samplePose(clip_, time_, translations_, rotations_, scales_);

		if (fadeRemaining_ > 0.0f)
		{
			fadeTime_ += deltaSeconds;
			fadeRemaining_ -= deltaSeconds;

			if (fadeRemaining_ > 0.0f && fadeClip_ < model_->clips.size())
			{
				const f32 fadeClipDuration = model_->clips[fadeClip_].duration;

				const f32 sampleTime = fadeClipDuration > 0.0f
					? std::fmod(fadeTime_, fadeClipDuration)
					: 0.0f;

				samplePose(fadeClip_, sampleTime, fadeTranslations_, fadeRotations_, fadeScales_);

				// How much of the OLD pose is still showing.
				const f32 old = fadeRemaining_ / fadeDuration_;

				for (size_t j = 0; j < model_->joints.size(); j++)
				{
					translations_[j] = translations_[j] + (fadeTranslations_[j] - translations_[j]) * old;
					scales_[j] = scales_[j] + (fadeScales_[j] - scales_[j]) * old;
					rotations_[j] = math::nlerp(rotations_[j], fadeRotations_[j], old);
				}
			}
		}

		for (size_t j = 0; j < model_->joints.size(); j++)
			locals_[j] = math::composeTRS(translations_[j], rotations_[j], scales_[j]);

		composeGlobals();
	}

	s32 Animator::findJoint(const char* nameSubstring) const
	{
		if (model_ == nullptr)
			return -1;

		for (size_t j = 0; j < model_->joints.size(); j++)
		{
			if (model_->joints[j].name.find(nameSubstring) != std::string::npos)
				return (s32)j;
		}

		return -1;
	}

	math::Vec3 Animator::jointPosition(u32 joint) const
	{
		if (joint >= globals_.size())
			return {};

		return { globals_[joint].m[12], globals_[joint].m[13], globals_[joint].m[14] };
	}

	void Animator::solveTwoBoneIK(u32 upper, u32 mid, u32 end, const math::Vec3& target, f32 weight)
	{
		if (!isReady() || weight <= 0.0f ||
			upper >= globals_.size() || mid >= globals_.size() || end >= globals_.size())
			return;

		const math::Vec3 a = jointPosition(upper);
		const math::Vec3 b = jointPosition(mid);
		const math::Vec3 c = jointPosition(end);

		const math::Vec3 t = c + (target - c) * weight;

		const f32 l1 = std::sqrt(math::dot(b - a, b - a));
		const f32 l2 = std::sqrt(math::dot(c - b, c - b));

		if (l1 < 1e-5f || l2 < 1e-5f)
			return;

		// The reach, clamped short of a locked knee: a fully straight chain has no
		// bend plane left to solve in, and pops as it crosses over.
		math::Vec3 toTarget = t - a;
		f32 d = std::sqrt(math::dot(toTarget, toTarget));

		const f32 maxReach = (l1 + l2) * 0.999f;
		const f32 minReach = std::fabs(l1 - l2) * 1.001f + 1e-4f;

		d = std::clamp(d, minReach, maxReach);

		if (std::sqrt(math::dot(toTarget, toTarget)) < 1e-6f)
			return;

		toTarget = math::normalize(toTarget);

		// A local working copy of the chain's locals, edited joint by joint. The
		// solve is three aims: point the whole chain at the target, open or close
		// the knee to the distance, aim again to land the end exactly.
		auto applyAt = [&](u32 joint, const math::Mat4& rotation, const math::Vec3& pivot)
		{
			const math::Mat4 spin = rotationAboutPoint(rotation, pivot);

			const s32 parent = model_->joints[joint].parent;
			const math::Mat4 newGlobal = globals_[joint] * spin;

			locals_[joint] = parent >= 0
				? newGlobal * math::inverse(globals_[parent])
				: newGlobal;

			// Only the subtree under the edited joint moves.
			composeGlobals();
		};

		// 1: aim the chain so the end lies along the target direction.
		{
			const math::Vec3 endDir = math::normalize(c - a);
			applyAt(upper, fromToRotation(endDir, toTarget), a);
		}

		// 2: the knee. Law of cosines gives the interior angle the distance wants;
		// rotate mid by the difference about the chain's own bend axis.
		{
			const math::Vec3 b1 = jointPosition(mid);
			const math::Vec3 c1 = jointPosition(end);
			const math::Vec3 a1 = jointPosition(upper);

			const math::Vec3 toUpper = math::normalize(a1 - b1);
			const math::Vec3 toEnd = math::normalize(c1 - b1);

			const f32 currentCos = std::clamp(math::dot(toUpper, toEnd), -1.0f, 1.0f);
			const f32 wantedCos = std::clamp(
				(l1 * l1 + l2 * l2 - d * d) / (2.0f * l1 * l2), -1.0f, 1.0f);

			math::Vec3 bendAxis = math::cross(toEnd, toUpper);
			const f32 bendLength = std::sqrt(math::dot(bendAxis, bendAxis));

			if (bendLength > 1e-6f)
			{
				bendAxis = bendAxis * (1.0f / bendLength);

				// Rotating toEnd about cross(toEnd, toUpper) by a positive angle
				// moves it towards toUpper -- that CLOSES the knee -- so the sign
				// is current minus wanted, not the other way round.
				const f32 delta = std::acos(currentCos) - std::acos(wantedCos);

				applyAt(mid, math::matFromQuat(quatFromAxisAngle(bendAxis, delta)), b1);
			}
		}

		// 3: the knee rotation moved the end off the aim line; one more aim at the
		// upper joint lands it.
		{
			const math::Vec3 a2 = jointPosition(upper);
			const math::Vec3 c2 = jointPosition(end);

			const math::Vec3 endDir = math::normalize(c2 - a2);
			const math::Vec3 wantDir = math::normalize(t - a2);

			applyAt(upper, fromToRotation(endDir, wantDir), a2);
		}
	}
}
