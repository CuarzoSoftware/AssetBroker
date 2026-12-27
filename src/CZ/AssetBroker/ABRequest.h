#ifndef CZ_ABREQUEST_H
#define CZ_ABREQUEST_H

#include <CZ/AssetBroker/AB.h>
#include <CZ/Ream/Ream.h>
#include <functional>
#include <memory>
#include <string>

/**
 * @brief An image being loaded in the background (see ABCore's async methods).
 *
 * Keep it while the image is wanted: destroying it cancels it (its callback never runs, and the
 * work is skipped if nobody else asked for the same image and it didn't start).
 *
 * @ingroup AssetBroker
 */
class CZ::ABRequest final
{
public:
    /**
     * @brief Called from the event loop (never from within the call that made the request) with the
     *        image, or nullptr and why.
     *
     * It may destroy the request.
     */
    using Callback = std::function<void(std::shared_ptr<RImage> image, ABError error)>;

    CZ_DISABLE_COPY(ABRequest)
    ~ABRequest() noexcept;

    /// The image, nullptr if it isn't ready (or it failed). Right after the request is made: it was cached.
    const std::shared_ptr<RImage> &image() const noexcept { return m_image; }

    /**
     * @brief Whether the callback can still be called.
     *
     * With an image() already, only if the file turns out to be newer than it.
     */
    bool pending() const noexcept { return m_pending; }

private:
    friend class ABAsync;
    ABRequest() noexcept = default;
    std::string m_key;
    std::shared_ptr<RImage> m_image;
    Callback m_callback;
    bool m_pending { false };
};

#endif // CZ_ABREQUEST_H
