#include <lscq/lscq.hpp>
#include <thread>  // for std::this_thread::yield()

namespace lscq {

namespace {
class ActiveOpsGuard {
   public:
    explicit ActiveOpsGuard(std::atomic<int>& counter) noexcept : counter_(counter) {
        counter_.fetch_add(1, std::memory_order_acq_rel);
    }

    ~ActiveOpsGuard() noexcept { counter_.fetch_sub(1, std::memory_order_acq_rel); }

    ActiveOpsGuard(const ActiveOpsGuard&) = delete;
    ActiveOpsGuard& operator=(const ActiveOpsGuard&) = delete;
    ActiveOpsGuard(ActiveOpsGuard&&) = delete;
    ActiveOpsGuard& operator=(ActiveOpsGuard&&) = delete;

   private:
    std::atomic<int>& counter_;
};

template <class T>
inline void prepare_node_for_use(typename LSCQ<T>::Node* node, std::size_t scqsize) {
    if (node == nullptr) {
        return;
    }

    node->next.store(nullptr, std::memory_order_relaxed);
    node->finalized.store(false, std::memory_order_relaxed);

    if (!node->scqp.reset_for_reuse()) {
        node->scqp.~SCQP<T>();
        new (&node->scqp) SCQP<T>(scqsize);
    }
}
}  // namespace

// ============================================================================
// Node Implementation
// ============================================================================

template <class T>
LSCQ<T>::Node::Node(std::size_t scqsize) : scqp(scqsize), next(nullptr), finalized(false) {}

// ============================================================================
// LSCQ Implementation
// ============================================================================

template <class T>
LSCQ<T>::LSCQ(std::size_t scqsize)
    : head_(nullptr),
      tail_(nullptr),
      scqsize_(scqsize),
      pool_([scqsize] { return new Node(scqsize); }),
      legacy_ebr_(nullptr) {
    // Create the initial node
    Node* initial = pool_.Get();
    prepare_node_for_use<T>(initial, scqsize_);
    head_.store(initial, std::memory_order_relaxed);
    tail_.store(initial, std::memory_order_relaxed);
}

template <class T>
LSCQ<T>::LSCQ(EBRManager& ebr, std::size_t scqsize) : LSCQ(scqsize) {
    legacy_ebr_ = &ebr;
}

template <class T>
LSCQ<T>::~LSCQ() {
    closing_.store(true, std::memory_order_release);

    while (active_ops_.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }

    // Reclaim all nodes in the linked list, then clear the pool (which also contains
    // previously retired nodes).
    Node* current = head_.load(std::memory_order_relaxed);
    while (current != nullptr) {
        Node* next = current->next.load(std::memory_order_relaxed);
        pool_.Put(current);
        current = next;
    }

    head_.store(nullptr, std::memory_order_relaxed);
    tail_.store(nullptr, std::memory_order_relaxed);

    pool_.Clear();
}

template <class T>
bool LSCQ<T>::enqueue(T* ptr) {
    if (ptr == nullptr) {
        return false;
    }

    if (closing_.load(std::memory_order_acquire)) {
        return false;
    }

    ActiveOpsGuard active_guard(active_ops_);

    // Re-check after publishing to active_ops_ to avoid a destructor race window.
    if (closing_.load(std::memory_order_acquire)) {
        return false;
    }

    // ByteDance pattern with yield for finalized waiting
    while (true) {
        Node* tail = tail_.load(std::memory_order_acquire);

        // ByteDance pattern: first check if next exists, help advance tail if so
        Node* next = tail->next.load(std::memory_order_acquire);
        if (next != nullptr) {
            // Help move tail->next into tail
            tail_.compare_exchange_strong(tail, next, std::memory_order_acq_rel,
                                          std::memory_order_acquire);
            continue;
        }

        // 1. Check if already finalized - if so, yield and retry
        if (tail->finalized.load(std::memory_order_acquire)) {
            std::this_thread::yield();
            continue;
        }

        // 2. Try to enqueue to the tail node's SCQP
        if (tail->scqp.enqueue(ptr)) {
            return true;
        }

        // 3. SCQP is full, execute Finalize mechanism
        bool expected_finalized = false;
        if (tail->finalized.compare_exchange_strong(
                expected_finalized, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
            // 3.1 Create a new node
            Node* new_node = pool_.Get();
            prepare_node_for_use<T>(new_node, scqsize_);

            // 3.2 Link to tail->next
            Node* expected_next = nullptr;
            if (!tail->next.compare_exchange_strong(expected_next, new_node,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
                // Another thread already linked a node
                pool_.Put(new_node);
            }
        }

        // 4. Check if next is set now and help advance
        next = tail->next.load(std::memory_order_acquire);
        if (next != nullptr) {
            // Help move tail->next into tail
            tail_.compare_exchange_strong(tail, next, std::memory_order_acq_rel,
                                          std::memory_order_acquire);
        }
        // Continue loop
    }
}

template <class T>
T* LSCQ<T>::dequeue() {
    if (closing_.load(std::memory_order_acquire)) {
        return nullptr;
    }

    ActiveOpsGuard active_guard(active_ops_);

    // Re-check after publishing to active_ops_ to avoid a destructor race window.
    if (closing_.load(std::memory_order_acquire)) {
        return nullptr;
    }

    // ByteDance pattern with threshold recovery for single-node case
    while (true) {
        Node* head = head_.load(std::memory_order_acquire);

        // 1. Try to dequeue from the head node's SCQP
        T* result = head->scqp.dequeue();
        if (result != nullptr) {
            return result;
        }

        // 2. cq does not have enough entries - check next
        Node* next = head->next.load(std::memory_order_acquire);
        if (next == nullptr) {
            // No next node - but threshold may be exhausted (false negative)
            // Reset threshold and retry a few times before returning empty
            for (int retry = 0; retry < 3; ++retry) {
                head->scqp.reset_threshold();
                result = head->scqp.dequeue();
                if (result != nullptr) {
                    return result;
                }
                // Check if next was added during retry
                next = head->next.load(std::memory_order_acquire);
                if (next != nullptr) {
                    break;  // Exit retry loop, continue main loop
                }
            }
            if (next == nullptr) {
                // Still no next node after retries - queue is truly empty
                return nullptr;
            }
        }

        // 3. cq.next is not empty, subsequent entries will be inserted into cq.next.
        //    Reset threshold and retry one more time (ByteDance key insight!)
        head->scqp.reset_threshold();
        result = head->scqp.dequeue();
        if (result != nullptr) {
            return result;
        }

        // 4. Advance head to next node
        if (head_.compare_exchange_strong(head, next, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
            // Successfully advanced head, return the old node to the pool
            pool_.Put(head);
        }
    }
}

// ============================================================================
// Explicit Template Instantiation
// ============================================================================

template class LSCQ<std::uint64_t>;
template class LSCQ<std::uint32_t>;

}  // namespace lscq
