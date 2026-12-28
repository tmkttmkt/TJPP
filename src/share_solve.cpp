/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_solve.cpp Exact solution of the equations of companies which hold shares of each other. */

#include "stdafx.h"
#include "share_solve.h"

#include "safeguards.h"

/** Number of the highest set bit plus one, 0 for 0. */
static int ShareBitLength(uint64_t value)
{
	int length = 0;
	for (int step = 32; step > 0; step /= 2) {
		if ((value >> step) != 0) {
			value >>= step;
			length += step;
		}
	}
	return length + (value != 0 ? 1 : 0);
}

ShareNum::ShareNum(uint64_t value)
{
	if (value == 0) return;
	const int shift = 64 - ShareBitLength(value);
	this->mantissa = value << shift;
	this->exponent = -shift;
}

/**
 * Get the nearest whole number.
 * @param limit Largest result, below 2^63.
 * @return The number, at most \a limit.
 */
uint64_t ShareNum::Round(uint64_t limit) const
{
	if (this->mantissa == 0 || this->exponent < -64) return 0;
	/* The highest bit is set, so a number with no negative exponent is at least 2^63. */
	if (this->exponent >= 0) return limit;
	uint64_t value;
	if (this->exponent == -64) {
		value = 1;
	} else {
		const int shift = -this->exponent;
		value = (this->mantissa >> shift) + ((this->mantissa >> (shift - 1)) & 1);
	}
	return std::min(value, limit);
}

ShareNum ShareNum::operator+(const ShareNum &other) const
{
	if (other.mantissa == 0) return *this;
	if (this->mantissa == 0) return other;
	const ShareNum &large = this->exponent >= other.exponent ? *this : other;
	const ShareNum &small = this->exponent >= other.exponent ? other : *this;
	const int shift = large.exponent - small.exponent;
	if (shift >= 64) return large;

	ShareNum result = large;
	const uint64_t add = small.mantissa >> shift;
	result.mantissa += add;
	if (result.mantissa < add) {
		result.mantissa = (result.mantissa >> 1) | (uint64_t{1} << 63);
		result.exponent++;
	}
	return result;
}

/** \a this - \a other, or zero when \a other is larger. */
ShareNum ShareNum::SubtractOrZero(const ShareNum &other) const
{
	if (other.mantissa == 0) return *this;
	if (!(other < *this)) return {};
	const int shift = this->exponent - other.exponent;
	if (shift >= 64) return *this;

	ShareNum result = *this;
	result.mantissa -= other.mantissa >> shift;
	if (result.mantissa == 0) return {};
	const int normalise = 64 - ShareBitLength(result.mantissa);
	result.mantissa <<= normalise;
	result.exponent -= normalise;
	return result;
}

bool ShareNum::operator<(const ShareNum &other) const
{
	if (this->mantissa == 0) return other.mantissa != 0;
	if (other.mantissa == 0) return false;
	if (this->exponent != other.exponent) return this->exponent < other.exponent;
	return this->mantissa < other.mantissa;
}

ShareNum ShareNum::operator*(const ShareNum &other) const
{
	if (this->mantissa == 0 || other.mantissa == 0) return {};
	const uint64_t a_low = this->mantissa & 0xFFFFFFFF, a_high = this->mantissa >> 32;
	const uint64_t b_low = other.mantissa & 0xFFFFFFFF, b_high = other.mantissa >> 32;
	const uint64_t low_low = a_low * b_low, low_high = a_low * b_high, high_low = a_high * b_low;
	const uint64_t middle = (low_low >> 32) + (low_high & 0xFFFFFFFF) + (high_low & 0xFFFFFFFF);
	uint64_t high = a_high * b_high + (low_high >> 32) + (high_low >> 32) + (middle >> 32);

	ShareNum result;
	result.exponent = this->exponent + other.exponent + 64;
	/* Both highest bits are set, so at most one shift is needed. */
	if ((high >> 63) == 0) {
		high = (high << 1) | ((middle >> 31) & 1);
		result.exponent--;
	}
	result.mantissa = high;
	return result;
}

ShareNum ShareNum::operator/(const ShareNum &other) const
{
	assert(other.mantissa != 0);
	if (this->mantissa == 0) return {};
	const uint64_t divisor = other.mantissa;

	/* Long division of mantissa * 2^63 or * 2^64, so that the quotient has its highest bit set. */
	uint64_t remainder = this->mantissa;
	ShareNum result;
	result.exponent = this->exponent - other.exponent - 63;
	uint64_t quotient = 0;
	int bits = 63;
	if (remainder >= divisor) {
		remainder -= divisor;
		quotient = 1;
	} else {
		bits = 64;
		result.exponent--;
	}
	for (int i = 0; i < bits; i++) {
		const bool carry = (remainder >> 63) != 0;
		remainder <<= 1;
		quotient <<= 1;
		if (carry || remainder >= divisor) {
			remainder -= divisor;
			quotient |= 1;
		}
	}
	result.mantissa = quotient;
	return result;
}

/**
 * Prepare the equations of a group of companies.
 * @param held Row by row: how many shares of company j company i holds. Zero for i == j.
 * @param issued Issued shares of each company.
 */
ShareSystem::ShareSystem(const std::vector<uint32_t> &held, const std::vector<uint32_t> &issued) : size(issued.size()), matrix(held.size()), pivots(issued.size())
{
	const size_t n = this->size;
	assert(held.size() == n * n);

	/* Part of each company which is not held within the group. */
	std::vector<ShareNum> leak(n);
	for (size_t j = 0; j < n; j++) {
		uint64_t inside = 0;
		for (size_t i = 0; i < n; i++) {
			inside += held[i * n + j];
			if (held[i * n + j] != 0) this->matrix[i * n + j] = ShareNum(held[i * n + j]) / ShareNum(issued[j]);
		}
		assert(inside <= issued[j]);
		leak[j] = ShareNum(issued[j] - inside) / ShareNum(issued[j]);
	}

	/* The diagonal is never taken as 1 minus something: it is the leak plus the rest of its column. */
	for (size_t k = 0; k < n; k++) {
		ShareNum pivot = leak[k];
		for (size_t i = k + 1; i < n; i++) pivot = pivot + this->matrix[i * n + k];
		/* Only zero for a part of the group which holds all of its own shares, which the commands refuse. */
		if (pivot.IsZero()) pivot = ShareNum(1);
		this->pivots[k] = pivot;

		for (size_t i = k + 1; i < n; i++) this->matrix[i * n + k] = this->matrix[i * n + k] / pivot;
		const ShareNum passed = leak[k] / pivot;
		for (size_t j = k + 1; j < n; j++) {
			const ShareNum above = this->matrix[k * n + j];
			if (above.IsZero()) continue;
			for (size_t i = k + 1; i < n; i++) {
				if (i != j) this->matrix[i * n + j] = this->matrix[i * n + j] + this->matrix[i * n + k] * above;
			}
			leak[j] = leak[j] + passed * above;
		}
	}
}

/** Solve x = r + A x. */
std::vector<ShareNum> ShareSystem::Solve(std::vector<ShareNum> r) const
{
	const size_t n = this->size;
	for (size_t k = 0; k < n; k++) {
		for (size_t i = k + 1; i < n; i++) r[i] = r[i] + this->matrix[i * n + k] * r[k];
	}
	for (size_t k = n; k-- > 0;) {
		ShareNum sum = r[k];
		for (size_t j = k + 1; j < n; j++) sum = sum + this->matrix[k * n + j] * r[j];
		r[k] = sum / this->pivots[k];
	}
	return r;
}

/** Solve m = y + A^T m. */
std::vector<ShareNum> ShareSystem::SolveTransposed(std::vector<ShareNum> y) const
{
	const size_t n = this->size;
	for (size_t k = 0; k < n; k++) {
		ShareNum sum = y[k];
		for (size_t j = 0; j < k; j++) sum = sum + this->matrix[j * n + k] * y[j];
		y[k] = sum / this->pivots[k];
	}
	for (size_t k = n; k-- > 0;) {
		for (size_t i = k + 1; i < n; i++) y[k] = y[k] + this->matrix[i * n + k] * y[i];
	}
	return y;
}

/**
 * Split a graph into the groups in which every node can be reached from every other one (Tarjan).
 * @param edges For each node the nodes it points to.
 * @return The groups, each one after all groups it points to.
 */
std::vector<std::vector<uint32_t>> FindShareGroups(const std::vector<std::vector<uint32_t>> &edges)
{
	const size_t n = edges.size();
	std::vector<std::vector<uint32_t>> groups;
	std::vector<uint32_t> order(n, 0), low(n, 0), open;
	std::vector<bool> is_open(n, false);
	std::vector<std::pair<uint32_t, size_t>> path; // Node and the next edge to follow.
	uint32_t next = 1;

	for (uint32_t root = 0; root < n; root++) {
		if (order[root] != 0) continue;
		path.emplace_back(root, 0);
		while (!path.empty()) {
			const uint32_t node = path.back().first;
			if (path.back().second == 0 && order[node] == 0) {
				order[node] = low[node] = next++;
				open.push_back(node);
				is_open[node] = true;
			}
			if (path.back().second < edges[node].size()) {
				const uint32_t to = edges[node][path.back().second++];
				if (order[to] == 0) {
					path.emplace_back(to, 0);
				} else if (is_open[to]) {
					low[node] = std::min(low[node], order[to]);
				}
				continue;
			}
			path.pop_back();
			if (!path.empty()) {
				const uint32_t parent = path.back().first;
				low[parent] = std::min(low[parent], low[node]);
			}
			if (low[node] != order[node]) continue;

			std::vector<uint32_t> &group = groups.emplace_back();
			uint32_t member;
			do {
				member = open.back();
				open.pop_back();
				is_open[member] = false;
				group.push_back(member);
			} while (member != node);
			std::ranges::sort(group);
		}
	}
	return groups;
}
