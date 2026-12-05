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

void heapify_up(HeapNode *arr, size_t sz, size_t pos)
{
    while (pos > 1)
    {
        uint64_t p_v = arr[pos / 2].val;

        uint64_t min_val = min_v(arr[pos].val, p_v);
        if (min_val == p_v)
            break;

        swap_node(arr + pos, arr + pos / 2);
        pos /= 2;
    }
}

void heapify_down(HeapNode *arr, size_t sz, size_t pos)
{
    while (pos < sz)
    {
        uint64_t l_v = (2 * pos < sz) ? arr[2 * pos].val : UINT64_MAX;
        uint64_t r_v = (2 * pos + 1 < sz) ? arr[2 * pos + 1].val : UINT64_MAX;

        uint64_t min_val = min_v(arr[pos].val, min_v(l_v, r_v));

        if (min_val == arr[pos].val)
            break;

        if (min_val == l_v)
        {
            swap_node(arr + pos, arr + 2 * pos);
            pos *= 2;
        }
        else
        {
            swap_node(arr + pos, arr + 2 * pos + 1);
            pos = pos * 2 + 1;
        }
    }
}