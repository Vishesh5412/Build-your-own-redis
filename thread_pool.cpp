#include "assert.h"
#include "thread_pool.h"

static void *worker(void *arg)
{
    while (true)
    {
        thread_pool *tp = (thread_pool *)arg;

        pthread_mutex_lock(&tp->mutex);
        while (tp->queue.empty())
        {
            pthread_cond_wait(&tp->cond, &tp->mutex);
        }

        to_do obj = tp->queue.front();

        tp->queue.pop_front();
        pthread_mutex_unlock(&tp->mutex);
        obj.f(obj.arg);
    }
    return NULL;
}

void thread_pool_init(thread_pool *tp, size_t total_threads)
{
    int rv = pthread_mutex_init(&tp->mutex, NULL);
    assert(rv == 0);

    rv = pthread_cond_init(&tp->cond, NULL);
    assert(rv == 0);

    tp->thread_arr.resize(total_threads);
    for (size_t i = 0; i < total_threads; i++)
    {
        rv = pthread_create(&tp->thread_arr[i], NULL, worker, (void *)tp);
        assert(rv == 0);
    }
}

// semi-code for producer
void thread_pool_queue(thread_pool *tp, void (*fxn)(void *), void *arg)
{
    pthread_mutex_lock(&tp->mutex);
    tp->queue.push_back(to_do{fxn, arg});
    pthread_cond_signal(&tp->cond);
    pthread_mutex_unlock(&tp->mutex);
}
