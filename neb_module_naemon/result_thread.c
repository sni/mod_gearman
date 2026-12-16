/******************************************************************************
 *
 * mod_gearman - distribute checks with gearman
 *
 * Copyright (c) 2010 Sven Nierlein - sven.nierlein@consol.de
 *
 * This file is part of mod_gearman.
 *
 *  mod_gearman is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  mod_gearman is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with mod_gearman.  If not, see <http://www.gnu.org/licenses/>.
 *
 *****************************************************************************/


/* include header */
#include "result_thread.h"
#include "utils.h"
#include "mod_gearman.h"
#include "gearman_utils.h"

extern mod_gm_opt_t *mod_gm_opt;
extern char hostname[GM_SMALLBUFSIZE];
extern volatile int gm_should_terminate;
extern unsigned long total_submit_jobs;
extern unsigned long total_submit_errors;
extern float current_submit_rate;
extern float current_avg_submit_duration;
extern double current_submit_max;

__thread EVP_CIPHER_CTX * result_ctx = NULL; /* make ssl context local in each thread */

/* fallback for results which did not provide a source */
static char gearman_worker_source_default[] = "Mod-Gearman Worker";

/*
* Host and service check_source pointers outlive individual check results.
* Keep one stable copy per distinct worker source for the lifetime of the process.
*/
#define WORKER_SOURCE_INITIAL_CAPACITY 64

static pthread_mutex_t worker_source_lock = PTHREAD_MUTEX_INITIALIZER;
static char **worker_sources = NULL;
static size_t worker_source_count = 0;
static size_t worker_source_capacity = 0;

static char *worker_source_intern(const char *value) {
    size_t bs_low, bs_high, bs_mid;
    int cmp;
    char *copy;

    if(value == NULL || value[0] == '\0')
        return NULL;

    pthread_mutex_lock(&worker_source_lock);

    /*
    * invariant: **worker_sources [0, worker_source_count) is populated and sorted
    * while the [worker_source_count, capacity) are free
    */

    /* binary search in the sorted array indices [0, worker_source_count) */
    bs_low = 0;
    bs_high = worker_source_count;
    while(bs_low < bs_high) {
        bs_mid = bs_low + (bs_high - bs_low) / 2;
        cmp = strcmp(worker_sources[bs_mid], value);
        if(cmp == 0) {
            char *found = worker_sources[bs_mid];
            pthread_mutex_unlock(&worker_source_lock);
            return found;
        }
        if(cmp < 0)
            bs_low = bs_mid + 1;
        else
            bs_high = bs_mid;
    }

    if(worker_source_count == worker_source_capacity) {
        size_t new_capacity = worker_source_capacity ? worker_source_capacity * 2 : WORKER_SOURCE_INITIAL_CAPACITY;
        worker_sources = gm_realloc(worker_sources, new_capacity * sizeof(*worker_sources));
        worker_source_capacity = new_capacity;
    }

    copy = gm_strdup(value);
    /*
    * shifts the elements starting from *bs_low to end, one to the right
    * since capacity is either doubled or array is freshly initialized, move is valid.
    * this frees up worker_sources[bs_low], then we write
    */
    memmove(&worker_sources[bs_low + 1], &worker_sources[bs_low],(worker_source_count - bs_low) * sizeof(*worker_sources));
    worker_sources[bs_low] = copy;
    worker_source_count++;

    pthread_mutex_unlock(&worker_source_lock);
    return copy;
}

static const char *gearman_worker_source_name(void *source) {
    if(!source){
        return gearman_worker_source_default;
    }
    return (const char *)source;
}

static struct check_engine mod_gearman_check_engine = {
    "Mod-Gearman",
    gearman_worker_source_name,
    NULL
};

/* callback for task completed */
void *result_worker( void * data ) {
    gearman_worker_st *worker = NULL;
    gearman_return_t ret;

    pthread_setname_np(pthread_self(), "gm-result");

    gm_log( GM_LOG_DEBUG, "worker thr-%ld started\n", pthread_self() );
    gm_log( GM_LOG_TRACE, "worker args: %s\n", (char*)data );

    result_ctx = mod_gm_crypt_init(mod_gm_opt->crypt_key);

    set_worker(&worker);

    while( gm_should_terminate == FALSE ) {
        ret = gearman_worker_work(worker);
        switch(ret) {
        case GEARMAN_SUCCESS:
        case GEARMAN_TIMEOUT:
            break;
        case GEARMAN_UNKNOWN_STATE:
        case GEARMAN_NO_JOBS:
        case GEARMAN_IO_WAIT:
            if( gm_should_terminate == TRUE )
                break;
            usleep(100000); // wait 100ms
            break;
        case GEARMAN_WORK_FAIL:
        default:
            gm_log( GM_LOG_ERROR, "worker error: %s\n", gearman_worker_error(worker));
            if( gm_should_terminate == TRUE )
                break;
            gm_free_worker(&worker);
            sleep(1);
            if( gm_should_terminate == TRUE )
                break;
            set_worker(&worker);
            break;
        }
    }

    gm_free_worker(&worker);

    mod_gm_crypt_deinit(result_ctx);
    gm_log( GM_LOG_DEBUG, "worker thr-%ld finished\n", pthread_self() );

    return NULL;
}

/* put back the result into the core */
void *get_results( gearman_job_st *job, __attribute__((__unused__)) void *context, size_t *result_size, gearman_return_t *ret_ptr ) {
    int transportmode;
    const char *workload;
    char *decrypted_data = NULL;
    char *decrypted_data_c;
    struct timeval now, core_start_time;
    check_result * chk_result;
    int active_check = TRUE;
    char *ptr;
    double now_f, core_starttime_f, starttime_f, finishtime_f, exec_time, latency;
    size_t wsize = 0;

    /* for calculating real latency */
    gettimeofday(&now,NULL);

    /* set size of result */
    *result_size = 0;

    /* set result pointer to success */
    *ret_ptr = GEARMAN_SUCCESS;

    /* get the data */
    wsize = gearman_job_workload_size(job);
    workload = (const char *)gearman_job_workload(job);
    if(workload == NULL) {
        *ret_ptr = GEARMAN_WORK_FAIL;
        return NULL;
    }
    gm_log( GM_LOG_TRACE, "got result %s\n", gearman_job_handle(job));
    gm_log( GM_LOG_TRACE, "%zu +++>\n%.*s\n<+++\n", wsize, (int)wsize, workload );

    /* decrypt data */
    if(mod_gm_opt->transportmode == GM_ENCODE_AND_ENCRYPT && mod_gm_opt->accept_clear_results == GM_ENABLED) {
        transportmode = GM_ENCODE_ACCEPT_ALL;
    } else {
        transportmode = mod_gm_opt->transportmode;
    }
    mod_gm_decrypt(result_ctx, &decrypted_data, workload, wsize, transportmode);
    decrypted_data_c = decrypted_data;

    if(!strcmp(workload, "check")) {
        char * result = gm_malloc(GM_BUFFERSIZE);
        *result_size = GM_BUFFERSIZE;
        snprintf(result, GM_BUFFERSIZE, "0:OK - result worker running on %s. Sending %.1f jobs/s (avg duration:%.3fms). Version: %s|worker=%i;;;0;%i avg_submit_duration=%.6fs;;;0;%.6f jobs=%luc errors=%luc",
                                            hostname,
                                            current_submit_rate,
                                            (current_avg_submit_duration*1000),
                                            GM_VERSION,
                                            mod_gm_opt->result_workers,
                                            mod_gm_opt->result_workers,
                                            current_avg_submit_duration,
                                            current_submit_max,
                                            total_submit_jobs,
                                            total_submit_errors
        );
        return((void*)result);
    }

    if(decrypted_data == NULL) {
        *ret_ptr = GEARMAN_WORK_FAIL;
        return NULL;
    }
    rtrim(decrypted_data);
    gm_log( GM_LOG_TRACE, "%zu --->\n%s\n<---\n", strlen(decrypted_data), decrypted_data );

    /*
     * save this result to a file, so when nagios crashes,
     * we have at least the crashed package
     */
#ifdef GM_DEBUG
    if(mod_gm_opt->debug_result == GM_ENABLED) {
        FILE * fd;
        fd = fopen( "/tmp/last_result_received.txt", "w+" );
        if(fd == NULL) {
            perror("fopen");
        } else {
            fputs( decrypted_data, fd );
            fclose( fd );
        }
    }
#endif

    /* naemon will free it after processing */
    if ( ( chk_result = ( check_result * )gm_malloc( sizeof *chk_result ) ) == 0 ) {
        *ret_ptr = GEARMAN_WORK_FAIL;
        gm_free(decrypted_data_c);
        return NULL;
    }
    init_check_result(chk_result);
    chk_result->scheduled_check     = TRUE;
    chk_result->engine              = &mod_gearman_check_engine;
    core_start_time.tv_sec          = 0;
    core_start_time.tv_usec         = 0;

    while ( (ptr = strsep(&decrypted_data, "\n" )) != NULL ) {
        char *key   = strsep( &ptr, "=" );
        char *value = strsep( &ptr, "\x0" );

        if ( key == NULL )
            continue;

        if ( !strcmp( key, "output" ) ) {
            if ( value == NULL ) {
                gm_free(chk_result->output);
                chk_result->output = gm_strdup("(null)");
            }
            else {

                char *tmp_newline = replace_str(value, "\\n", "\n");
                if (tmp_newline == NULL) {
                    gm_free(chk_result->output);
                    chk_result->output = gm_strdup("(null)");
                } else {
                    gm_free(chk_result->output);
                    chk_result->output = gm_strdup( tmp_newline );
                }

                gm_free(tmp_newline);
            }
        }

        if ( value == NULL || !strcmp( value, "") )
            break;

        if ( !strcmp( key, "host_name" ) ) {
            gm_free(chk_result->host_name);
            chk_result->host_name = gm_strdup( value );
        } else if ( !strcmp( key, "service_description" ) ) {
            gm_free(chk_result->service_description);
            chk_result->service_description = gm_strdup( value );
        } else if ( !strcmp( key, "source" ) ) {
            chk_result->source = worker_source_intern(value);
        } else if ( !strcmp( key, "check_options" ) ) {
            chk_result->check_options = atoi( value );
        } else if ( !strcmp( key, "scheduled_check" ) ) {
            chk_result->scheduled_check = atoi( value );
        } else if ( !strcmp( key, "type" ) && !strcmp( value, "passive" ) ) {
            active_check=FALSE;
        } else if ( !strcmp( key, "exited_ok" ) ) {
            chk_result->exited_ok = atoi( value );
        } else if ( !strcmp( key, "early_timeout" ) ) {
            chk_result->early_timeout = atoi( value );
        } else if ( !strcmp( key, "return_code" ) ) {
            chk_result->return_code = atoi( value );
        } else if ( !strcmp( key, "core_start_time" ) ) {
            string2timeval(value, &core_start_time);
        } else if ( !strcmp( key, "start_time" ) ) {
            string2timeval(value, &chk_result->start_time);
        } else if ( !strcmp( key, "finish_time" ) ) {
            string2timeval(value, &chk_result->finish_time);
        } else if ( !strcmp( key, "latency" ) ) { // used by send_gearman
            chk_result->latency = atof( value );
        }
    }

    if ( chk_result->host_name == NULL || chk_result->output == NULL ) {
        *ret_ptr= GEARMAN_WORK_FAIL;
        gm_log( GM_LOG_ERROR, "discarded invalid job (%s), check your encryption settings\n", gearman_job_handle( job ) );
        free_check_result(chk_result);
        gm_free(chk_result);
        gm_free(decrypted_data_c);
        return NULL;
    }

    if ( chk_result->service_description != NULL ) {
        chk_result->object_check_type    = SERVICE_CHECK;
        chk_result->check_type           = SERVICE_CHECK_ACTIVE;
        if(active_check == FALSE )
            chk_result->check_type       = SERVICE_CHECK_PASSIVE;
    } else {
        chk_result->object_check_type    = HOST_CHECK;
        chk_result->check_type           = HOST_CHECK_ACTIVE;
        if(active_check == FALSE )
            chk_result->check_type       = HOST_CHECK_PASSIVE;
    }

    /* fill some maybe missing options */
    if(chk_result->start_time.tv_sec  == 0) {
        chk_result->start_time.tv_sec = (unsigned long)time(NULL);
    }
    if(chk_result->finish_time.tv_sec  == 0) {
        chk_result->finish_time.tv_sec = (unsigned long)time(NULL);
    }
    if(core_start_time.tv_sec  == 0) {
        core_start_time.tv_sec = (unsigned long)time(NULL);
    }

    /* calculate real latency */
    now_f            = timeval2double(&now);
    core_starttime_f = timeval2double(&core_start_time);            // time before job was sent to gearmand
    starttime_f      = timeval2double(&chk_result->start_time);     // ts when check started on worker
    finishtime_f     = timeval2double(&chk_result->finish_time);    // ts when check finished on worker
    exec_time        = finishtime_f - starttime_f;
    latency          = now_f - exec_time - core_starttime_f;

    if(latency < 0)
        latency = 0;
    if(chk_result->latency < 0)
        chk_result->latency = 0;

    chk_result->latency += latency;

    /* this check is not a freshnes check */
    chk_result->check_options    = chk_result->check_options & ! CHECK_OPTION_FRESHNESS_CHECK;

    if ( chk_result->service_description != NULL ) {
        gm_log( GM_LOG_DEBUG, "service job completed: %s %s: exit %d, latency: %0.3f, exec_time: %0.3f\n", chk_result->host_name, chk_result->service_description, chk_result->return_code, chk_result->latency, exec_time );
    } else {
        gm_log( GM_LOG_DEBUG, "host job completed: %s: exit %d, latency: %0.3f, exec_time: %0.3f\n", chk_result->host_name, chk_result->return_code, chk_result->latency, exec_time );
    }

    /* add result to result list */
    mod_gm_add_result_to_list( chk_result );

    /* reset pointer */
    chk_result = NULL;

    gm_free(decrypted_data_c);

    return NULL;
}

/* get the worker */
int set_worker( gearman_worker_st **worker ) {
    gm_free_worker(worker);

    gearman_worker_st *w = create_worker(mod_gm_opt->server_list);
    if(w == NULL) {
        return GM_ERROR;
    }
    *worker = w;

    if ( mod_gm_opt->result_queue == NULL ) {
        gm_log( GM_LOG_ERROR, "got no result queue!\n" );
        return GM_ERROR;
    }
    gm_log( GM_LOG_DEBUG, "started result_worker thread for queue: %s\n", mod_gm_opt->result_queue );

    if(worker_add_function( w, mod_gm_opt->result_queue, get_results ) != GM_OK) {
        return GM_ERROR;
    }

    /* short timeout so the worker notices gm_should_terminate quickly on shutdown */
    gearman_worker_set_timeout(w, 250);

    return GM_OK;
}
