/*
 * WiVRn VR streaming
 * Copyright (C) 2025  Patrick Nicolas <patricknicolas@laposte.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "tracking_control.h"
#include "configuration.h"

#include "driver/wivrn_connection.h"
#include "wivrn_config.h"
#include <magic_enum_containers.hpp>
#include <ranges>

namespace
{
bool controller_pose(wivrn::device_id device)
{
	using enum wivrn::device_id;
	switch (device)
	{
		case LEFT_GRIP:
		case RIGHT_GRIP:
		case LEFT_AIM:
		case RIGHT_AIM:
		case LEFT_PALM:
		case RIGHT_PALM:
		case LEFT_PINCH_POSE:
		case RIGHT_PINCH_POSE:
		case LEFT_POKE:
		case RIGHT_POKE:
			return true;
		default:
			return false;
	}
}
} // namespace

wivrn::tracking_control::tracking_control(wivrn_connection & cnx) :
        cnx(cnx),
        controller_prediction_limit_ns(configuration().controller_max_extrapolation * 1'000'000),
        next(std::chrono::steady_clock::now() + step)
{}

bool wivrn::tracking_control::advance(std::chrono::steady_clock::time_point now)
{
	if (next > now)
		return false;
	next += step;
	return true;
}

void wivrn::tracking_control::add_request(device_id device, XrTime now, XrTime at_ns, XrTime produced_ns, bool request_unpredicted)
{
	std::lock_guard lock(mutex);
	XrDuration prediction = at_ns - now;
	reqs[device].min_prediction = std::min(reqs[device].min_prediction, prediction);
	reqs[device].max_prediction = std::max(reqs[device].max_prediction, prediction);
	reqs[device].request_unpredicted |= request_unpredicted;

	if (produced_ns)
		motions_to_photons = std::max(motions_to_photons, at_ns - produced_ns);

	const bool have_sample = std::ranges::any_of(last_control.pattern, [=](const auto & sample) {
		return sample.device == device && (!request_unpredicted || sample.prediction_ns == 0);
	});
	if (not have_sample)
	{
		try
		{
			if (request_unpredicted || (controller_prediction_limit_ns >= 0 && controller_pose(device)))
			{
				last_control.pattern.push_back({.device = device, .prediction_ns = 0});
				cnx.send_control(to_headset::tracking_control(last_control));
			}
			else
			{
				cnx.send_control(to_headset::tracking_control(last_control));
				last_control.pattern.push_back({.device = device, .prediction_ns = prediction});
			}
		}
		catch (...)
		{
			// ignore network errors
		}
	}
}

void wivrn::tracking_control::resolve(XrDuration frame_time, XrDuration latency)
{
	decltype(this->reqs) reqs;
	{
		std::lock_guard lock(mutex);
		std::swap(reqs, this->reqs);
	}

	wivrn::to_headset::tracking_control res{};

	for (auto [device, req]: std::ranges::enumerate_view(reqs))
	{
		// Skip unset data
		if (req.min_prediction > req.max_prediction)
			continue;

		XrDuration step = frame_time;
		switch (device_id(device))
		{
			// High frequency, but not extrapolation
			case device_id::EYE_GAZE:
				req.min_prediction = latency;
				req.max_prediction = frame_time + latency;
				step = 3'000'000;
				break;

			// High frequency polling for those
			case device_id::HEAD:
			case device_id::LEFT_GRIP:
			case device_id::LEFT_AIM:
			case device_id::LEFT_PALM:
			case device_id::RIGHT_GRIP:
			case device_id::RIGHT_AIM:
			case device_id::RIGHT_PALM:
			case device_id::LEFT_PINCH_POSE:
			case device_id::RIGHT_PINCH_POSE:
				step = 3'000'000;
				break;

			// Face tracking can't extrapolate
			case device_id::FACE:
				res.pattern.push_back({
				        .device = device_id(device),
				        .prediction_ns = 0,
				});
				break;
			default:
				break;
		}

		req.min_prediction = std::clamp(req.min_prediction + latency, 0l, max_extrapolation_ns);
		req.max_prediction = std::clamp(req.max_prediction + latency, 0l, max_extrapolation_ns);

		const bool limited = controller_prediction_limit_ns >= 0 && controller_pose(device_id(device));
		if (limited)
		{
			req.min_prediction = 0;
			req.max_prediction = std::min(req.max_prediction, controller_prediction_limit_ns);
		}

		// The wrist needs a current sample alongside the requested finger samples.
		if (req.request_unpredicted && req.min_prediction > 0)
			res.pattern.push_back({.device = device_id(device), .prediction_ns = 0});

		for (int64_t t = req.min_prediction; t < req.max_prediction + step; t += step)
		{
			res.pattern.push_back({
			        .device = device_id(device),
			        .prediction_ns = limited ? std::min(t, req.max_prediction) : t,
			});
		}
	}

	{
		std::lock_guard lock(mutex);
		res.motions_to_photons = motions_to_photons;
		last_control = res;
		motions_to_photons = 0;
	}
	cnx.send_control(std::move(res));
}
