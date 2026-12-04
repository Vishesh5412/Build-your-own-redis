#pragma once
#include <stddef.h>

struct DLL_node
{
    DLL_node *prev = NULL;
    DLL_node *next = NULL;
};

inline void DLL_init(DLL_node *node)
{
    node->prev = node;
    node->next = node;
}

inline bool DLL_is_empty(DLL_node *node)
{
    return (node->next == node);
}

inline void DLL_detatch(DLL_node *node)
{
    DLL_node *prev = node->prev;
    DLL_node *next = node->next;

    prev->next = next;
    next->prev = prev;
}

inline void DLL_insert_en(DLL_node *head, DLL_node *node) // insert at end ie. in back of head in case of DLL
{
    DLL_node *prev = head->prev;
    prev->next = node;
    node->prev = prev;
    node->next = head;
    head->prev = node;
}