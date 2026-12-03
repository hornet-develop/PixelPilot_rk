#include "runtime_state.hpp"

#include <cassert>

#include "../time_util.h"

namespace runtime {

int signal_flag = 0;
int frm_eos = 0;
std::atomic<bool> video_present{false};
bool update_osd_video_size = false;

namespace {
pthread_mutex_t g_osd_plane_mutex = PTHREAD_MUTEX_INITIALIZER;
}

pthread_mutex_t &osd_plane_mutex()
{
    return g_osd_plane_mutex;
}

VideoSync &VideoSync::instance()
{
    static VideoSync sync;
    return sync;
}

void VideoSync::init()
{
    int ret = pthread_mutex_init(&mutex_, NULL);
    assert(!ret);
    ret = pthread_cond_init(&cond_, NULL);
    assert(!ret);
}

void VideoSync::destroy()
{
    int ret = pthread_cond_destroy(&cond_);
    assert(!ret);
    ret = pthread_mutex_destroy(&mutex_);
    assert(!ret);
}

void VideoSync::post_frame(int fb_id, uint64_t decoding_pts)
{
    int ret = pthread_mutex_lock(&mutex_);
    assert(!ret);
    pending_fb_id_ = fb_id;
    pending_pts_ = decoding_pts;
    ret = pthread_cond_signal(&cond_);
    assert(!ret);
    ret = pthread_mutex_unlock(&mutex_);
    assert(!ret);
}

void VideoSync::post_osd_update()
{
    int ret = pthread_mutex_lock(&mutex_);
    assert(!ret);
    osd_update_ready_ = true;
    ret = pthread_cond_signal(&cond_);
    assert(!ret);
    ret = pthread_mutex_unlock(&mutex_);
    assert(!ret);
}

void VideoSync::wake()
{
    int ret = pthread_mutex_lock(&mutex_);
    assert(!ret);
    ret = pthread_cond_signal(&cond_);
    assert(!ret);
    ret = pthread_mutex_unlock(&mutex_);
    assert(!ret);
}

bool VideoSync::wait_for_work(DisplayWork &work)
{
    int ret = pthread_mutex_lock(&mutex_);
    assert(!ret);
    while (pending_fb_id_ == 0 && !osd_update_ready_) {
        pthread_cond_wait(&cond_, &mutex_);
        assert(!ret);
        if (pending_fb_id_ == 0 && (frm_eos || signal_flag)) {
            ret = pthread_mutex_unlock(&mutex_);
            assert(!ret);
            return false;
        }
    }
    work.fb_id = pending_fb_id_;
    work.osd_update = osd_update_ready_;
    work.decoding_pts = work.fb_id != 0 ? pending_pts_ : get_time_ms();
    pending_fb_id_ = 0;
    osd_update_ready_ = false;
    ret = pthread_mutex_unlock(&mutex_);
    assert(!ret);
    return true;
}

}  // namespace runtime
