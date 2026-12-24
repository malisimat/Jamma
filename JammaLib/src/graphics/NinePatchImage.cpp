#include "NinePatchImage.h"
#include <algorithm>

using namespace graphics;
using namespace utils;

std::array<GLfloat, 162> NinePatchImage::BuildPositions(
	unsigned int borderX,
	unsigned int borderY,
	Size2d size)
{
	const auto xBounds = BuildBounds(borderX, size.Width);
	const auto yBounds = BuildBounds(borderY, size.Height);
	std::array<GLfloat, 162> positions = {};
	auto outIndex = 0u;

	for (auto row = 0; row < CellsPerAxis; ++row)
	{
		for (auto col = 0; col < CellsPerAxis; ++col)
		{
			const auto x0 = static_cast<GLfloat>(xBounds[col]);
			const auto x1 = static_cast<GLfloat>(xBounds[col + 1]);
			const auto y0 = static_cast<GLfloat>(yBounds[row]);
			const auto y1 = static_cast<GLfloat>(yBounds[row + 1]);

			const GLfloat verts[VertsPerCell * FloatsPerVertex] = {
				x0, y0, 0.0f,
				x1, y0, 0.0f,
				x0, y1, 0.0f,
				x0, y1, 0.0f,
				x1, y0, 0.0f,
				x1, y1, 0.0f
			};

			for (auto v : verts)
				positions[outIndex++] = v;
		}
	}

	return positions;
}

std::array<unsigned int, 4> NinePatchImage::BuildBounds(unsigned int border, unsigned int extent)
{
	const auto left = (std::min)(border, extent);
	const auto right = extent > left ? (std::max)(left, extent - left) : left;
	return { 0u, left, right, extent };
}
