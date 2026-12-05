#include <stddef.h>
#include <stdint.h>
#include "minheap.h"

template <typename T>
static T min_v(T a, T b)
{
    return (a < b) ? a : b;
}

template <typename T>
static void swap_node(T *_addr1, T *_addr2)
{
    T temp = *_addr1;
    *_addr1 = *_addr2;
    *_addr2 = temp;
}

void heapify_up(HeapNode *arr, size_t sz)
{
    size_t i = sz - 1;
    while (i > 1)
    {
        uint64_t p_v = arr[i / 2].val;

        uint64_t min_val = min_v(arr[i].val, p_v);
        if (min_val == p_v)
            break;

        swap_node(arr + i, arr + i / 2);
        i = i / 2;
    }
}

void heapify_down(HeapNode *arr, size_t sz)
{
    size_t i = 1;
    while (i < sz)
    {
        uint64_t l_v = (2 * i < sz) ? arr[2 * i].val : UINT64_MAX;
        uint64_t r_v = (2 * i + 1 < sz) ? arr[2 * i + 1].val : UINT64_MAX;

        uint64_t min_val = min_v(arr[i].val, min_v(l_v, r_v));

        if (min_val == arr[i].val)
            break;

        if (min_val == l_v)
        {
            swap_node(arr + i, arr + 2 * i);
            i = 2 * i;
        }
        else
        {
            swap_node(arr + i, arr + 2 * i + 1);
            i = 2 * i + 1;
        }
    }
}