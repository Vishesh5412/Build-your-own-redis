#pragma once
#include <pthread.h>
#include <vector>
#include <deque>
using namespace std;

struct to_do
{
    void (*f)(void *);
    void *arg;
};

struct thread_pool
{
    vector<pthread_t> thread_arr;
    deque <to_do> queue;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
};

void thread_pool_init(thread_pool *tp, size_t total_threads);
void thread_pool_queue(thread_pool *tp, void (*fxn)(void *), void *arg);
