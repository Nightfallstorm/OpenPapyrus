#pragma once

namespace Source::BSScript::Internal
{
	// Instruction reader, reads a stream of bits like a file. Appears to be little endian, but unconfirmed
	struct BSBitReader
	{
		std::uint64_t const* word; // 00 - Current 64-bit value the reader is positioned on
		std::uint64_t bitOffset;   // 08 - Offset within the 64-bit value - Should always be 0-63

		std::uint32_t getBitPosition(const void* instructionDataStart) const
		{
			const auto wordPosition = (reinterpret_cast<std::uintptr_t>(word) - reinterpret_cast<std::uintptr_t>(instructionDataStart)) * 8;
			const uint32_t instructionBitPosition = bitOffset + wordPosition;
			return instructionBitPosition;
		}

		/**
		 * Read X bits into the stream, moving the reader head the same amount of bits ("consuming" the bits)
		 * @example readRawBits(2) returns a 2-bit value inside the 64-bit integer, equal to the 2-bit contents read
		 * @example readRawBits(10) returns a 10-bit value inside the 64-bit integer, equal to the 10-bit contents read
		 * @param count Amount of bits to read (MUST be less than 64)
		 * @return unsigned 64-bit integer containing the bits read

		 */
		std::uint64_t readRawBits(const size_t count)
		{
			assert(count < 0x40);
			assert(bitOffset < 0x40);
			std::uint64_t result{ 0 };
			const std::uint64_t bitMask = (std::uint64_t{1} << count) - 1;

			// Ingest all bits for the current word, truncating bits behind the bitOffset (reader head)
			result = *word >> (bitOffset & 0x3f);
			if (bitOffset + count > 0x40) {
				// Read crosses into the next word boundary, gather remaining bits from the next word
				result += (word[1] << ((0x40 - bitOffset) & 0x3F));
			}

			// Finally, chop off all unwanted bits
			result &= bitMask;

			// Update reader head position
			// Move word boundary in 64-bit increments of the bitOffset
			word = &word[(bitOffset + count) >> 6];
			// Move bitOffset by count, rolling over from 64
			bitOffset = (bitOffset + count) & 0x3F;

			return result;
		}
	};

	static_assert(sizeof(BSBitReader) == 0x10);
}