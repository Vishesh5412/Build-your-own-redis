#pragma once
#include <stdint.h>
#include <stddef.h>

struct HeapNode
{
    uint64_t val;
    size_t *idx; // points to Entry::index
};

bool heap_is_empty(HeapNode *arr, size_t sz);
void heapify_up(HeapNode *arr, size_t sz, size_t pos);
void heapify_down(HeapNode *arr, size_t sz, size_t pos);