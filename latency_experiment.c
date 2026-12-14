#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/neutrino.h>

#define ITERATIONS 100
#define LOAD_COUNT 10
#define MODE_COUNT 5
#define SERVER_WORK_MS 2
#define LOAD_DELAY_NS 1000000L

static const unsigned load_values_ms[LOAD_COUNT] =
    {0, 2, 4, 6, 8, 10, 12, 16, 20, 50};

enum mode {
    MODE_SEM = 0,
    MODE_CV = 1,
    MODE_MSG_FIXED = 2,
    MODE_MSG = 3,
    MODE_LOCK = 4
};

enum load_trigger {
    TRIGGER_TIMER = 0,
    TRIGGER_INJECT = 1
};

struct message {
    uint32_t iteration;
};

struct context {
    enum mode mode;
    enum load_trigger load_trigger;
    unsigned load_ms;
    int channel_id;
    int connection_id;
    sem_t controller_go;
    sem_t client_done;
    sem_t load_start;
    sem_t load_done;
    sem_t request;
    sem_t reply;
    sem_t locked;
    pthread_mutex_t lock_mutex;
    pthread_mutex_t cv_mutex;
    pthread_cond_t cv_request;
    pthread_cond_t cv_reply;
    int cv_request_pending;
    int cv_reply_pending;
    atomic_int load_ran_before_reply;
    struct timespec request_started;
    double latency_us[ITERATIONS];
    int load_ran_values[ITERATIONS];
};

struct sample {
    double latency_us;
    int load_ran_before_reply;
};

static struct sample results[MODE_COUNT][LOAD_COUNT][ITERATIONS];

static void fail_errno(const char *operation)
{
    int error = errno;
    fprintf(stderr, "%s failed: %s\n", operation, strerror(error));
    exit(EXIT_FAILURE);
}

static void fail_code(const char *operation, int error)
{
    fprintf(stderr, "%s failed: %s\n", operation, strerror(error));
    exit(EXIT_FAILURE);
}

static void check_sem_wait(sem_t *sem, const char *operation)
{
    while (sem_wait(sem) == -1) {
        if (errno != EINTR) {
            fail_errno(operation);
        }
    }
}

static void check_clock_gettime(clockid_t clock_id, struct timespec *time_value,
                                const char *operation)
{
    if (clock_gettime(clock_id, time_value) == -1) {
        fail_errno(operation);
    }
}

static int64_t timespec_to_ns(const struct timespec *time_value)
{
    return (int64_t)time_value->tv_sec * INT64_C(1000000000) +
           (int64_t)time_value->tv_nsec;
}

static void burn_cpu_ms(unsigned duration_ms)
{
    struct timespec start;
    struct timespec now;
    int64_t duration_ns = (int64_t)duration_ms * INT64_C(1000000);

    check_clock_gettime(CLOCK_THREAD_CPUTIME_ID, &start,
                        "clock_gettime(CLOCK_THREAD_CPUTIME_ID)");
    do {
        check_clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now,
                            "clock_gettime(CLOCK_THREAD_CPUTIME_ID)");
    } while (timespec_to_ns(&now) - timespec_to_ns(&start) < duration_ns);
}

static void wait_until_load_deadline(const struct timespec *request_started)
{
    struct timespec deadline = *request_started;
    int result;

    deadline.tv_nsec += LOAD_DELAY_NS;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    do {
        result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
    } while (result == EINTR);
    if (result != 0) {
        fail_code("clock_nanosleep", result);
    }
}

static void set_single_core(void)
{
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)1) == -1) {
        fail_errno("ThreadCtl(_NTO_TCTL_RUNMASK)");
    }
}

static void run_server_work(struct context *context)
{
    if (context->load_trigger == TRIGGER_INJECT) {
        burn_cpu_ms(1);
        if (sem_post(&context->load_start) == -1) {
            fail_errno("sem_post(load_start)");
        }
        burn_cpu_ms(1);
    } else {
        burn_cpu_ms(SERVER_WORK_MS);
    }
}

static void *server_thread(void *argument)
{
    struct context *context = argument;
    unsigned iteration;

    set_single_core();
    for (iteration = 0; iteration < ITERATIONS; iteration++) {
        if (context->mode == MODE_SEM) {
            check_sem_wait(&context->request, "sem_wait(request)");
            run_server_work(context);
            if (sem_post(&context->reply) == -1) {
                fail_errno("sem_post(reply)");
            }
        } else if (context->mode == MODE_CV) {
            int result;

            result = pthread_mutex_lock(&context->cv_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_lock(cv_mutex)", result);
            }
            while (!context->cv_request_pending) {
                result = pthread_cond_wait(&context->cv_request,
                                           &context->cv_mutex);
                if (result != 0) {
                    fail_code("pthread_cond_wait(cv_request)", result);
                }
            }
            context->cv_request_pending = 0;
            result = pthread_mutex_unlock(&context->cv_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_unlock(cv_mutex)", result);
            }

            run_server_work(context);

            result = pthread_mutex_lock(&context->cv_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_lock(cv_mutex)", result);
            }
            context->cv_reply_pending = 1;
            result = pthread_cond_broadcast(&context->cv_reply);
            if (result != 0) {
                fail_code("pthread_cond_broadcast(cv_reply)", result);
            }
            result = pthread_mutex_unlock(&context->cv_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_unlock(cv_mutex)", result);
            }
        } else if (context->mode == MODE_LOCK) {
            int result;

            check_sem_wait(&context->request, "sem_wait(request)");
            result = pthread_mutex_lock(&context->lock_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_lock(lock_mutex)", result);
            }
            if (sem_post(&context->locked) == -1) {
                fail_errno("sem_post(locked)");
            }
            run_server_work(context);
            result = pthread_mutex_unlock(&context->lock_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_unlock(lock_mutex)", result);
            }
        } else {
            struct message request;
            struct message reply;
            int receive_id = MsgReceive(context->channel_id, &request,
                                        sizeof(request), NULL);
            if (receive_id == -1) {
                fail_errno("MsgReceive");
            }
            if (request.iteration != iteration) {
                fprintf(stderr, "MsgReceive returned an unexpected iteration\n");
                exit(EXIT_FAILURE);
            }
            run_server_work(context);
            reply.iteration = request.iteration;
            if (MsgReply(receive_id, EOK, &reply, sizeof(reply)) == -1) {
                fail_errno("MsgReply");
            }
        }
    }
    return NULL;
}

static void *load_thread(void *argument)
{
    struct context *context = argument;
    unsigned iteration;

    set_single_core();
    for (iteration = 0; iteration < ITERATIONS; iteration++) {
        check_sem_wait(&context->load_start, "sem_wait(load_start)");
        if (context->load_trigger == TRIGGER_TIMER) {
            wait_until_load_deadline(&context->request_started);
        }
        atomic_store_explicit(&context->load_ran_before_reply, 1,
                              memory_order_relaxed);
        burn_cpu_ms(context->load_ms);
        if (sem_post(&context->load_done) == -1) {
            fail_errno("sem_post(load_done)");
        }
    }
    return NULL;
}

static void *client_thread(void *argument)
{
    struct context *context = argument;
    unsigned iteration;

    set_single_core();
    for (iteration = 0; iteration < ITERATIONS; iteration++) {
        struct timespec request_started;
        struct timespec response_received;

        check_sem_wait(&context->controller_go, "sem_wait(controller_go)");
        check_clock_gettime(CLOCK_MONOTONIC, &request_started,
                            "clock_gettime(CLOCK_MONOTONIC)");
        atomic_store_explicit(&context->load_ran_before_reply, 0,
                              memory_order_relaxed);
        context->request_started = request_started;
        if (context->load_trigger == TRIGGER_TIMER) {
            if (sem_post(&context->load_start) == -1) {
                fail_errno("sem_post(load_start)");
            }
        }

        if (context->mode == MODE_SEM) {
            if (sem_post(&context->request) == -1) {
                fail_errno("sem_post(request)");
            }
            check_sem_wait(&context->reply, "sem_wait(reply)");
        } else if (context->mode == MODE_CV) {
            int result;

            result = pthread_mutex_lock(&context->cv_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_lock(cv_mutex)", result);
            }
            context->cv_request_pending = 1;
            result = pthread_cond_broadcast(&context->cv_request);
            if (result != 0) {
                fail_code("pthread_cond_broadcast(cv_request)", result);
            }
            result = pthread_mutex_unlock(&context->cv_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_unlock(cv_mutex)", result);
            }

            result = pthread_mutex_lock(&context->cv_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_lock(cv_mutex)", result);
            }
            while (!context->cv_reply_pending) {
                result = pthread_cond_wait(&context->cv_reply,
                                           &context->cv_mutex);
                if (result != 0) {
                    fail_code("pthread_cond_wait(cv_reply)", result);
                }
            }
            context->cv_reply_pending = 0;
            result = pthread_mutex_unlock(&context->cv_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_unlock(cv_mutex)", result);
            }
        } else if (context->mode == MODE_LOCK) {
            int result;

            if (sem_post(&context->request) == -1) {
                fail_errno("sem_post(request)");
            }
            check_sem_wait(&context->locked, "sem_wait(locked)");
            result = pthread_mutex_lock(&context->lock_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_lock(lock_mutex)", result);
            }
            result = pthread_mutex_unlock(&context->lock_mutex);
            if (result != 0) {
                fail_code("pthread_mutex_unlock(lock_mutex)", result);
            }
        } else {
            struct message request = {(uint32_t)iteration};
            struct message reply;
            if (MsgSend(context->connection_id, &request, sizeof(request),
                        &reply, sizeof(reply)) == -1) {
                fail_errno("MsgSend");
            }
            if (reply.iteration != iteration) {
                fprintf(stderr, "MsgSend returned an unexpected iteration\n");
                exit(EXIT_FAILURE);
            }
        }

        context->load_ran_values[iteration] =
            atomic_load_explicit(&context->load_ran_before_reply,
                                 memory_order_relaxed);
        check_clock_gettime(CLOCK_MONOTONIC, &response_received,
                            "clock_gettime(CLOCK_MONOTONIC)");
        context->latency_us[iteration] =
            (double)(timespec_to_ns(&response_received) -
                     timespec_to_ns(&request_started)) /
            1000.0;
        if (sem_post(&context->client_done) == -1) {
            fail_errno("sem_post(client_done)");
        }
    }
    return NULL;
}

static void *controller_thread(void *argument)
{
    struct context *context = argument;
    unsigned iteration;

    set_single_core();
    for (iteration = 0; iteration < ITERATIONS; iteration++) {
        if (sem_post(&context->controller_go) == -1) {
            fail_errno("sem_post(controller_go)");
        }
        check_sem_wait(&context->client_done, "sem_wait(client_done)");
        check_sem_wait(&context->load_done, "sem_wait(load_done)");
    }
    return NULL;
}

static pthread_t create_thread(void *(*entry)(void *), struct context *context,
                               int priority, const char *name)
{
    pthread_attr_t attributes;
    struct sched_param scheduling;
    pthread_t thread;
    int result;

    result = pthread_attr_init(&attributes);
    if (result != 0) {
        fail_code("pthread_attr_init", result);
    }
    result = pthread_attr_setschedpolicy(&attributes, SCHED_FIFO);
    if (result != 0) {
        fail_code("pthread_attr_setschedpolicy", result);
    }
    result = pthread_attr_setinheritsched(&attributes, PTHREAD_EXPLICIT_SCHED);
    if (result != 0) {
        fail_code("pthread_attr_setinheritsched", result);
    }
    scheduling.sched_priority = priority;
    result = pthread_attr_setschedparam(&attributes, &scheduling);
    if (result != 0) {
        fail_code("pthread_attr_setschedparam", result);
    }
    result = pthread_create(&thread, &attributes, entry, context);
    if (result != 0) {
        fail_code(name, result);
    }
    result = pthread_attr_destroy(&attributes);
    if (result != 0) {
        fail_code("pthread_attr_destroy", result);
    }
    return thread;
}

static void run_case(enum mode mode, enum load_trigger load_trigger,
                     unsigned load_ms, unsigned mode_index, unsigned load_index)
{
    struct context context;
    pthread_t server;
    pthread_t load;
    pthread_t client;
    pthread_t controller;
    unsigned iteration;
    int result;
    pthread_mutexattr_t mutex_attributes;
    int cv_initialized = 0;
    int lock_initialized = 0;

    memset(&context, 0, sizeof(context));
    context.mode = mode;
    context.load_trigger = load_trigger;
    context.load_ms = load_ms;
    context.channel_id = -1;
    context.connection_id = -1;
    atomic_init(&context.load_ran_before_reply, 0);

    if (sem_init(&context.controller_go, 0, 0) == -1 ||
        sem_init(&context.client_done, 0, 0) == -1 ||
        sem_init(&context.load_start, 0, 0) == -1 ||
        sem_init(&context.load_done, 0, 0) == -1 ||
        sem_init(&context.request, 0, 0) == -1 ||
        sem_init(&context.reply, 0, 0) == -1 ||
        sem_init(&context.locked, 0, 0) == -1) {
        fail_errno("sem_init");
    }

    if (mode == MODE_LOCK) {
        result = pthread_mutexattr_init(&mutex_attributes);
        if (result != 0) {
            fail_code("pthread_mutexattr_init", result);
        }
        result = pthread_mutexattr_setprotocol(&mutex_attributes,
                                               PTHREAD_PRIO_INHERIT);
        if (result != 0) {
            fail_code("pthread_mutexattr_setprotocol", result);
        }
        result = pthread_mutex_init(&context.lock_mutex, &mutex_attributes);
        if (result != 0) {
            fail_code("pthread_mutex_init(lock_mutex)", result);
        }
        lock_initialized = 1;
        result = pthread_mutexattr_destroy(&mutex_attributes);
        if (result != 0) {
            fail_code("pthread_mutexattr_destroy", result);
        }
    }

    if (mode == MODE_CV) {
        result = pthread_mutexattr_init(&mutex_attributes);
        if (result != 0) {
            fail_code("pthread_mutexattr_init", result);
        }
        result = pthread_mutexattr_setprotocol(&mutex_attributes,
                                               PTHREAD_PRIO_INHERIT);
        if (result != 0) {
            fail_code("pthread_mutexattr_setprotocol", result);
        }
        result = pthread_mutex_init(&context.cv_mutex, &mutex_attributes);
        if (result != 0) {
            fail_code("pthread_mutex_init(cv_mutex)", result);
        }
        cv_initialized = 1;
        result = pthread_mutexattr_destroy(&mutex_attributes);
        if (result != 0) {
            fail_code("pthread_mutexattr_destroy", result);
        }
        result = pthread_cond_init(&context.cv_request, NULL);
        if (result != 0) {
            fail_code("pthread_cond_init(cv_request)", result);
        }
        result = pthread_cond_init(&context.cv_reply, NULL);
        if (result != 0) {
            fail_code("pthread_cond_init(cv_reply)", result);
        }
    }

    if (mode == MODE_MSG_FIXED || mode == MODE_MSG) {
        context.channel_id = ChannelCreate(
            mode == MODE_MSG_FIXED ? _NTO_CHF_FIXED_PRIORITY : 0);
        if (context.channel_id == -1) {
            fail_errno("ChannelCreate");
        }
        context.connection_id =
            ConnectAttach(0, 0, context.channel_id, _NTO_SIDE_CHANNEL, 0);
        if (context.connection_id == -1) {
            fail_errno("ConnectAttach");
        }
    }

    server = create_thread(server_thread, &context, 10, "pthread_create(server)");
    load = create_thread(load_thread, &context, 20, "pthread_create(load)");
    client = create_thread(client_thread, &context, 30, "pthread_create(client)");
    controller =
        create_thread(controller_thread, &context, 40, "pthread_create(controller)");

    result = pthread_join(controller, NULL);
    if (result != 0) {
        fail_code("pthread_join(controller)", result);
    }
    result = pthread_join(client, NULL);
    if (result != 0) {
        fail_code("pthread_join(client)", result);
    }
    result = pthread_join(load, NULL);
    if (result != 0) {
        fail_code("pthread_join(load)", result);
    }
    result = pthread_join(server, NULL);
    if (result != 0) {
        fail_code("pthread_join(server)", result);
    }

    for (iteration = 0; iteration < ITERATIONS; iteration++) {
        results[mode_index][load_index][iteration].latency_us =
            context.latency_us[iteration];
        results[mode_index][load_index][iteration].load_ran_before_reply =
            context.load_ran_values[iteration];
    }

    if (mode == MODE_MSG_FIXED || mode == MODE_MSG) {
        if (ConnectDetach(context.connection_id) == -1) {
            fail_errno("ConnectDetach");
        }
        if (ChannelDestroy(context.channel_id) == -1) {
            fail_errno("ChannelDestroy");
        }
    }

    if (cv_initialized) {
        result = pthread_cond_destroy(&context.cv_reply);
        if (result != 0) {
            fail_code("pthread_cond_destroy(cv_reply)", result);
        }
        result = pthread_cond_destroy(&context.cv_request);
        if (result != 0) {
            fail_code("pthread_cond_destroy(cv_request)", result);
        }
        result = pthread_mutex_destroy(&context.cv_mutex);
        if (result != 0) {
            fail_code("pthread_mutex_destroy(cv_mutex)", result);
        }
    }

    if (lock_initialized) {
        result = pthread_mutex_destroy(&context.lock_mutex);
        if (result != 0) {
            fail_code("pthread_mutex_destroy(lock_mutex)", result);
        }
    }

    if (sem_destroy(&context.controller_go) == -1 ||
        sem_destroy(&context.client_done) == -1 ||
        sem_destroy(&context.load_start) == -1 ||
        sem_destroy(&context.load_done) == -1 ||
        sem_destroy(&context.request) == -1 ||
        sem_destroy(&context.reply) == -1 ||
        sem_destroy(&context.locked) == -1) {
        fail_errno("sem_destroy");
    }
}

static int compare_samples(const void *left, const void *right)
{
    const struct sample *left_sample = left;
    const struct sample *right_sample = right;

    if (left_sample->latency_us < right_sample->latency_us) {
        return -1;
    }
    if (left_sample->latency_us > right_sample->latency_us) {
        return 1;
    }
    return 0;
}

static void print_results(void)
{
    static const char *const mode_names[MODE_COUNT] =
        {"sem", "cv", "msg_fixed", "msg", "lock"};
    struct sample sorted[ITERATIONS];
    unsigned mode;
    unsigned load_index;
    unsigned iteration;

    if (printf("mode,load_ms,iter,latency_us,load_ran_before_reply\n") < 0) {
        fail_errno("printf");
    }
    for (mode = 0; mode < MODE_COUNT; mode++) {
        for (load_index = 0; load_index < LOAD_COUNT; load_index++) {
            for (iteration = 0; iteration < ITERATIONS; iteration++) {
                if (printf("%s,%u,%u,%.3f,%d\n", mode_names[mode],
                           load_values_ms[load_index], iteration + 1,
                           results[mode][load_index][iteration].latency_us,
                           results[mode][load_index][iteration]
                               .load_ran_before_reply) < 0) {
                    fail_errno("printf");
                }
            }
        }
    }
    if (printf("summary,mode,load_ms,median_us,p95_us,max_us,"
               "inversion_hits\n") < 0) {
        fail_errno("printf");
    }

    for (mode = 0; mode < MODE_COUNT; mode++) {
        for (load_index = 0; load_index < LOAD_COUNT; load_index++) {
            double median;
            double p95;
            double maximum;
            unsigned load_ran_count = 0;

            for (iteration = 0; iteration < ITERATIONS; iteration++) {
                sorted[iteration] = results[mode][load_index][iteration];
                load_ran_count += (unsigned)sorted[iteration].load_ran_before_reply;
            }
            qsort(sorted, ITERATIONS, sizeof(sorted[0]), compare_samples);
            median = (sorted[ITERATIONS / 2 - 1].latency_us +
                      sorted[ITERATIONS / 2].latency_us) /
                     2.0;
            p95 = sorted[94].latency_us;
            maximum = sorted[ITERATIONS - 1].latency_us;
            if (printf("summary,%s,%u,%.3f,%.3f,%.3f,%u\n", mode_names[mode],
                       load_values_ms[load_index], median, p95, maximum,
                       load_ran_count) < 0) {
                fail_errno("printf");
            }
        }
    }
    if (fflush(stdout) == EOF) {
        fail_errno("fflush(stdout)");
    }
}

int main(int argc, char **argv)
{
    enum load_trigger load_trigger = TRIGGER_TIMER;
    unsigned mode;
    unsigned load_index;

    if (argc > 2 ||
        (argc == 2 && strcmp(argv[1], "timer") != 0 &&
         strcmp(argv[1], "inject") != 0)) {
        fprintf(stderr, "usage: %s [timer|inject]\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (argc == 2 && strcmp(argv[1], "inject") == 0) {
        load_trigger = TRIGGER_INJECT;
    }

    for (mode = 0; mode < MODE_COUNT; mode++) {
        for (load_index = 0; load_index < LOAD_COUNT; load_index++) {
            run_case((enum mode)mode, load_trigger, load_values_ms[load_index],
                     mode, load_index);
        }
    }
    print_results();
    return EXIT_SUCCESS;
}
