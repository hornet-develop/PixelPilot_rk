#include "video_sync.hpp"

#include "../time_util.h"
#include "app_state.hpp"

void VideoSync::post_frame(int fb_id, uint64_t decoding_pts)
{
    std::lock_guard<std::mutex> lock(mutex_);
    pending_fb_id_ = fb_id;
    pending_pts_ = decoding_pts;
    cond_.notify_one();
}

void VideoSync::post_osd_update()
{
    std::lock_guard<std::mutex> lock(mutex_);
    osd_update_ready_ = true;
    cond_.notify_one();
}

void VideoSync::wake()
{
    std::lock_guard<std::mutex> lock(mutex_);
    cond_.notify_one();
}

std::optional<DisplayWork> VideoSync::wait_for_work()
{
    std::unique_lock<std::mutex> lock(mutex_);
    while (pending_fb_id_ == 0 && !osd_update_ready_) {
        cond_.wait(lock);
        if (pending_fb_id_ == 0 && state_.should_stop()) {
            return std::nullopt;
        }
    }

    DisplayWork work;
    work.fb_id = pending_fb_id_;
    work.osd_update = osd_update_ready_;
    work.decoding_pts = work.fb_id != 0 ? pending_pts_ : get_time_ms();
    pending_fb_id_ = 0;
    osd_update_ready_ = false;
    return work;
}
