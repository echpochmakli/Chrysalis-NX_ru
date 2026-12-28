// core/Animation.cpp
#include <nxui/core/Animation.hpp>
#include <algorithm>

namespace nxui {

AnimationManager& AnimationManager::instance() {
    static AnimationManager inst;
    return inst;
}

void AnimationManager::update(float dt) {
    // Snapshot active animations so callbacks calling add()/clear() cannot
    // invalidate iterators or references into m_anims!
    auto batch = m_anims;
    for (auto& a : batch) {
        if (a && a->isRunning())
            a->update(dt);
    }
    m_anims.erase(std::remove_if(m_anims.begin(), m_anims.end(),
        [](auto& a){ return !a || a->isFinished(); }), m_anims.end());
}

void AnimationManager::add(std::shared_ptr<Animation> a) { m_anims.push_back(std::move(a)); }

bool AnimationManager::anyMoving() const {
    return std::any_of(m_anims.begin(), m_anims.end(),
        [](const auto& a) { return a->isMoving(); });
}
void AnimationManager::clear() { m_anims.clear(); }

} // namespace nxui
