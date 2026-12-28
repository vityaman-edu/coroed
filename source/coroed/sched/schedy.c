#include "schedy.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <threads.h>

#include "kthread.h"

#ifndef SCHED_WORKERS_COUNT
#define SCHED_WORKERS_COUNT 8
#endif

enum { LEVELS = 3, BOOST_INTERVAL = 64 };
static const unsigned budget[LEVELS] = {1, 2, 4};

struct worker {
  struct kthread thread;
  struct uthread scheduler;
  kthread_id_t id;
  size_t steps, finished;
};

struct task {
  struct uthread* thread;
  struct worker* worker;
  struct task* next;
  unsigned level, used;
  size_t epoch;
  bool finished;
};

struct queue {
  struct task* head;
  struct task* tail;
};

static struct worker workers[SCHED_WORKERS_COUNT];
static mtx_t lock;
static cnd_t available;
static struct queue ready[LEVELS];
static size_t live, dispatches;

static void check(int status) {
  if (status != thrd_success) {
    abort();
  }
}

static void append(struct queue* queue, struct task* first, struct task* last) {
  if (queue->tail) {
    queue->tail->next = first;
  } else {
    queue->head = first;
  }
  queue->tail = last;
}

static void enqueue(struct task* task) {
  task->next = NULL;
  append(&ready[task->level], task, task);
  check(cnd_signal(&available));
}

static void promote(struct task* task) {
  task->epoch = dispatches / BOOST_INTERVAL;
  task->level = 0;
  task->used = 0;
}

static struct task* acquire(void) {
  check(mtx_lock(&lock));
  while (live) {
    if (dispatches && dispatches % BOOST_INTERVAL == 0) {
      for (unsigned i = 1; i < LEVELS; ++i) {
        if (ready[i].head) {
          append(&ready[0], ready[i].head, ready[i].tail);
          ready[i] = (struct queue){0};
        }
      }
    }
    for (unsigned i = 0; i < LEVELS; ++i) {
      struct queue* queue = &ready[i];
      struct task* task = queue->head;
      if (!task) {
        continue;
      }
      queue->head = task->next;
      if (!queue->head) {
        queue->tail = NULL;
      }
      if (task->epoch != dispatches / BOOST_INTERVAL) {
        promote(task);
      }
      ++dispatches;
      check(mtx_unlock(&lock));
      return task;
    }
    check(cnd_wait(&available, &lock));
  }
  check(mtx_unlock(&lock));
  return NULL;
}

static int run(void* arg) {
  struct worker* worker = arg;
  worker->id = kthread_id();
  struct task* task;
  while ((task = acquire())) {
    task->worker = worker;
    uthread_switch(&worker->scheduler, task->thread);
    ++worker->steps;
    if (task->finished) {
      ++worker->finished;
      uthread_free(task->thread);
      free(task);
      check(mtx_lock(&lock));
      if (--live == 0) {
        check(cnd_broadcast(&available));
      }
    } else {
      check(mtx_lock(&lock));
      if (task->epoch != dispatches / BOOST_INTERVAL) {
        promote(task);
      } else if (++task->used == budget[task->level]) {
        task->used = 0;
        if (task->level + 1 < LEVELS) {
          ++task->level;
        }
      }
      enqueue(task);
    }
    check(mtx_unlock(&lock));
  }
  return 0;
}

void task_yield(struct task* caller) {
  uthread_switch(caller->thread, &caller->worker->scheduler);
}

void task_exit(struct task* caller) {
  caller->finished = true;
  task_yield(caller);
  abort();
}

task_t sched_submit(uthread_routine entry, void* argument) {
  struct task* task = calloc(1, sizeof(*task));
  if (!task || !(task->thread = uthread_allocate())) {
    perror("sched_submit");
    abort();
  }
  uthread_set_entry(task->thread, entry);
  uthread_set_arg_0(task->thread, task);
  uthread_set_arg_1(task->thread, argument);
  task_t handle = {.task = task};
  check(mtx_lock(&lock));
  ++live;
  promote(task);
  enqueue(task);
  check(mtx_unlock(&lock));
  return handle;
}

task_t task_submit(struct task* caller, uthread_routine entry, void* argument) {
  (void)caller;
  return sched_submit(entry, argument);
}

void sched_init(void) {
  check(mtx_init(&lock, mtx_plain));
  check(cnd_init(&available));
  live = dispatches = 0;
}

void sched_start(void) {
  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    workers[i] = (struct worker){0};
    if (kthread_create(&workers[i].thread, run, &workers[i]) != KTHREAD_SUCCESS) {
      abort();
    }
  }
}

void sched_wait(void) {
  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    if (kthread_join(&workers[i].thread) != KTHREAD_SUCCESS) {
      abort();
    }
  }
}

void sched_print_statistics(void) {
  size_t count = 0;
  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    count += workers[i].finished;
  }
  printf("\nsched statistics\n|- tasks executed %zu\n|- steps done     %zu\n",
         count, dispatches);
  for (size_t i = 0; i < SCHED_WORKERS_COUNT; ++i) {
    struct worker* w = &workers[i];
    printf("|- worker %zu %zu\n   |- steps     %zu\n   |- finished  %zu\n",
           i, w->id, w->steps, w->finished);
  }
}

void sched_destroy(void) {
  assert(live == 0);
  cnd_destroy(&available);
  mtx_destroy(&lock);
}
