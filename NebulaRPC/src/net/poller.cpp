#include "nebula/net/poller.h"

#include "nebula/net/channel.h"
#include "nebula/net/epoll_poller.h"
#include "nebula/net/event_loop.h"

namespace nebula::net {

void Poller::assertInLoopThread() const { owner_loop_->assertInLoopThread(); }

bool Poller::hasChannel(Channel* channel) const {
    assertInLoopThread();
    const auto iterator = channels_.find(channel->fd());
    return iterator != channels_.end() && iterator->second == channel;
}

std::unique_ptr<Poller> Poller::createDefaultPoller(EventLoop* loop) {
    return std::make_unique<EpollPoller>(loop);
}

}  // namespace nebula::net
