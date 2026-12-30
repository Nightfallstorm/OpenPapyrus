#pragma once

namespace Source::Storage
{
	// Destroys the chunked string queue: releases every queued string (freeing head chunks as they are used up), then every chunk left
	template <class T, std::size_t N>
	void ClearScrapChunkQueue(RE::BSScript::ScrapChunkQueue<T, N>& a_queue)
	{
		using Chunk = RE::BSScript::ScrapChunkQueue<T, N>::Chunk;

		const auto resetToEmpty = [&] {
			a_queue.writePos = nullptr;
			a_queue.readPos = nullptr;
			a_queue.lastChunkLink = &a_queue.firstChunk;
			a_queue.lastChunk = nullptr;
		};

		while (a_queue.count != 0) {
			std::destroy_at(a_queue.readPos);
			++a_queue.readPos;

			Chunk* head = a_queue.firstChunk;
			if (a_queue.readPos >= head->items + std::size(head->items)) {
				Chunk* next = head->next;
				if (head != a_queue.lastChunk) {
					a_queue.readPos = reinterpret_cast<T*>(next);
				} else {
					resetToEmpty();  // That was the only chunk
				}
				a_queue.heap->Deallocate(head);
				a_queue.firstChunk = next;
			}
			--a_queue.count;
		}

		// Whatever chunks remain (partially used or never used)
		while (a_queue.firstChunk != nullptr) {
			Chunk* head = a_queue.firstChunk;
			Chunk* next = head->next;
			if (head != a_queue.lastChunk) {
				a_queue.readPos = reinterpret_cast<T*>(next);
			} else {
				resetToEmpty();
			}
			a_queue.heap->Deallocate(head);
			a_queue.firstChunk = next;
		}

		resetToEmpty();

		// Spare chunks
		while (a_queue.freeList != nullptr) {
			Chunk* chunk = a_queue.freeList;
			Chunk* next = chunk->next;
			a_queue.heap->Deallocate(chunk);
			a_queue.freeList = next;
		}
	}

	// Reserves the next slot at the back of the chunked queue, the caller constructs the element in it
	template <class T, std::size_t N>
	T* AllocateQueueSlot(RE::BSScript::ScrapChunkQueue<T, N>& a_queue)
	{
		using Chunk = RE::BSScript::ScrapChunkQueue<T, N>::Chunk;

		Chunk* last = a_queue.lastChunk;
		if (last == nullptr || a_queue.writePos == last->items + std::size(last->items)) {
			// No chunk yet, or the last chunk is full
			Chunk* chunk = a_queue.freeList;
			if (chunk == nullptr) {
				chunk = static_cast<Chunk*>(a_queue.heap->Allocate(sizeof(Chunk), 8));
			} else {
				a_queue.freeList = chunk->next;
			}

			if (chunk != nullptr) {
				chunk->next = nullptr;
				*a_queue.lastChunkLink = chunk;
				a_queue.lastChunkLink = &chunk->next;
			}

			const bool hadReader = a_queue.readPos != nullptr;
			a_queue.lastChunk = chunk;
			a_queue.writePos = chunk->items;  // Strings start at offset 0
			if (!hadReader) {
				a_queue.readPos = chunk->items;
			}
		}

		T* slot = a_queue.writePos;
		++a_queue.count;
		a_queue.writePos = slot + 1;
		return slot;
	}
}
