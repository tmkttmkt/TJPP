/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/**
 * @file share_solve.h Exact solution of the equations of companies which hold shares of each other.
 *
 * All of it is integer arithmetic, as every client of a network game has to get the same result.
 */

#ifndef SHARE_SOLVE_H
#define SHARE_SOLVE_H

#include <vector>

/** A number which is not negative, as mantissa and exponent of two. Values of a circle of holdings can get very large. */
struct ShareNum {
	uint64_t mantissa = 0; ///< Highest bit set, or zero for the number zero.
	int32_t exponent = 0;  ///< The number is \a mantissa * 2^\a exponent.

	ShareNum() = default;
	ShareNum(uint64_t value);

	bool IsZero() const { return this->mantissa == 0; }
	uint64_t Round(uint64_t limit) const;

	ShareNum operator+(const ShareNum &other) const;
	ShareNum operator*(const ShareNum &other) const;
	ShareNum operator/(const ShareNum &other) const;
	ShareNum SubtractOrZero(const ShareNum &other) const;
	bool operator<(const ShareNum &other) const;
};

/**
 * The equations of a group of companies which hold shares of each other. With A[i][j] being the part of company j which
 * company i holds, it solves x = r + A x (what a company is worth with the shares it holds) and m = y + A^T m (which part
 * of a company belongs to somebody, through the companies which hold shares of it).
 *
 * The elimination only adds, multiplies and divides numbers which are not negative, so it stays exact to the last bits
 * even when almost every share is held within the group. There must be no part of the group of which every share is
 * held within that part, see #IsShareStructureOpen.
 */
class ShareSystem {
public:
	ShareSystem(const std::vector<uint32_t> &held, const std::vector<uint32_t> &issued);

	std::vector<ShareNum> Solve(std::vector<ShareNum> r) const;
	std::vector<ShareNum> SolveTransposed(std::vector<ShareNum> y) const;

private:
	size_t size;                 ///< Number of companies.
	std::vector<ShareNum> matrix; ///< Row by row: above the diagonal the upper factor, below it the multipliers.
	std::vector<ShareNum> pivots; ///< Diagonal of the upper factor.
};

std::vector<std::vector<uint32_t>> FindShareGroups(const std::vector<std::vector<uint32_t>> &edges);

#endif /* SHARE_SOLVE_H */
