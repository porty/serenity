/*
 * Copyright (c) 2025, Sönke Holz <soenke.holz@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteBuffer.h>
#include <LibCore/System.h>
#include <LibTest/TestCase.h>
#include <LibThreading/Thread.h>

#include <fcntl.h>
#include <sched.h>
#include <serenity.h>
#include <sys/mman.h>
#include <sys/wait.h>

// A dead simple single-use barrier to make sure that page faults happen simultaneously.
// It spins instead of using blocking to ensure that both threads start causing page faults with a minimal time gap.
template<u32 NUMBER_OF_WAITERS>
class SpinningBarrier {
public:
    SpinningBarrier()
    {
        auto* shared_region = MUST(Core::System::mmap(nullptr, sizeof(State), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
        m_state = new (shared_region) State;
    }

    void wait()
    {
        auto ticket = m_state->threads_waiting.fetch_add(1, AK::memory_order_acq_rel) + 1;

        if (ticket >= NUMBER_OF_WAITERS) {
            m_state->release.store(true, AK::memory_order_release);
        } else {
            while (!m_state->release.load(AK::memory_order_acquire)) { }
        }
    }

    ~SpinningBarrier()
    {
        m_state->~State();
        MUST(Core::System::munmap(m_state, sizeof(State)));
    }

private:
    struct State {
        Atomic<u32> threads_waiting { 0 };
        Atomic<bool> release { false };
    }* m_state;
};

// These tests check that two threads simultaneously causing page faults on the same page don't result in a crash or kernel panic.

static constexpr size_t AMOUNT_MEMORY = 32 * MiB;
static constexpr size_t PAGE_COUNT = AMOUNT_MEMORY / PAGE_SIZE;

TEST_CASE(anonymous_mmap_race)
{
    // This test case covers page faults on pages that have been committed but not yet allocated.

    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, AMOUNT_MEMORY, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem] { munmap(const_cast<u8*>(mem), AMOUNT_MEMORY); };

    SpinningBarrier<2> barrier;

    auto thread1 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[i * PAGE_SIZE] = i;

        return 0;
    });

    auto thread2 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[i * PAGE_SIZE] = i + 50;

        return 0;
    });

    thread1->start();
    thread2->start();

    MUST(thread1->join());
    MUST(thread2->join());

    for (size_t i = 0; i < PAGE_COUNT; i++) {
        // This assumes that bytewise memory accesses are atomic.
        EXPECT(mem[i * PAGE_SIZE] == (i & 0xff)
            || mem[i * PAGE_SIZE] == ((i + 50) & 0xff));
    }
}

static_assert(PAGE_SIZE > 16); // All of the following tests have the (hopefully always true) assumption that PAGE_SIZE > 16.

TEST_CASE(anonymous_mmap_race2)
{
    // This test case covers page faults on pages that have been committed but not yet allocated.

    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, AMOUNT_MEMORY, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem] { munmap(const_cast<u8*>(mem), AMOUNT_MEMORY); };

    SpinningBarrier<2> barrier;

    auto thread1 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[i * PAGE_SIZE] = i;

        return 0;
    });

    auto thread2 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[(i * PAGE_SIZE) + 16] = i + 50;

        return 0;
    });

    thread1->start();
    thread2->start();

    MUST(thread1->join());
    MUST(thread2->join());

    for (size_t i = 0; i < PAGE_COUNT; i++) {
        EXPECT_EQ(mem[i * PAGE_SIZE], (i & 0xff));
        EXPECT_EQ(mem[(i * PAGE_SIZE) + 16], ((i + 50) & 0xff));
    }
}

TEST_CASE(anonymous_noreserve_mmap_race)
{
    // This test case covers page faults on uncommitted pages.

    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, AMOUNT_MEMORY, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem] { munmap(const_cast<u8*>(mem), AMOUNT_MEMORY); };

    SpinningBarrier<2> barrier;

    auto thread1 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[i * PAGE_SIZE] = i;

        return 0;
    });

    auto thread2 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[(i * PAGE_SIZE) + 16] = i + 50;

        return 0;
    });

    thread1->start();
    thread2->start();

    MUST(thread1->join());
    MUST(thread2->join());

    for (size_t i = 0; i < PAGE_COUNT; i++) {
        EXPECT_EQ(mem[i * PAGE_SIZE], (i & 0xff));
        EXPECT_EQ(mem[(i * PAGE_SIZE) + 16], ((i + 50) & 0xff));
    }
}

TEST_CASE(anonymous_cow_mmap_thread_race)
{
    // This test case covers simultaneous copy-on-write page faults in two child threads.

    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, AMOUNT_MEMORY, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem] { munmap(const_cast<u8*>(mem), AMOUNT_MEMORY); };

    // Cause page faults in every allocated page to ensure that all memory is allocated.
    // This is needed to make all of these pages copy-on-write after the fork().
    for (size_t i = 0; i < PAGE_COUNT; i++)
        mem[i * PAGE_SIZE] = i;

    pid_t pid = fork();
    VERIFY(pid != -1);

    // All pages in both the parent and child should be COW now.

    if (pid == 0) {
        SpinningBarrier<2> barrier;

        auto thread1 = Threading::Thread::construct([mem, &barrier] {
            barrier.wait();
            for (size_t i = 0; i < PAGE_COUNT; i++)
                mem[i * PAGE_SIZE] = i;

            return 0;
        });

        auto thread2 = Threading::Thread::construct([mem, &barrier] {
            barrier.wait();
            for (size_t i = 0; i < PAGE_COUNT; i++)
                mem[(i * PAGE_SIZE) + 16] = i + 50;

            return 0;
        });

        thread1->start();
        thread2->start();

        MUST(thread1->join());
        MUST(thread2->join());

        for (size_t i = 0; i < PAGE_COUNT; i++) {
            EXPECT_EQ(mem[i * PAGE_SIZE], (i & 0xff));
            EXPECT_EQ(mem[(i * PAGE_SIZE) + 16], ((i + 50) & 0xff));
        }

        munmap(const_cast<u8*>(mem), AMOUNT_MEMORY);
        _exit(0);
    }

    int status = 0;
    waitpid(pid, &status, 0);
}

TEST_CASE(anonymous_cow_mmap_child_parent_race)
{
    // This test case covers simultaneous copy-on-write page faults in the parent and child process.

    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, AMOUNT_MEMORY, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem] { munmap(const_cast<u8*>(mem), AMOUNT_MEMORY); };

    // Cause page faults in every allocated page to ensure that all memory is allocated.
    // This is needed to make all of these pages copy-on-write after the fork().
    for (size_t i = 0; i < PAGE_COUNT; i++)
        mem[i * PAGE_SIZE] = i;

    SpinningBarrier<2> barrier;

    pid_t pid = fork();
    VERIFY(pid != -1);

    // All pages in both the parent and child should be COW now.

    if (pid == 0) {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[i * PAGE_SIZE] = i;

        munmap(const_cast<u8*>(mem), AMOUNT_MEMORY);
        _exit(0);
    }

    barrier.wait();
    for (size_t i = 0; i < PAGE_COUNT; i++)
        mem[(i * PAGE_SIZE) + 16] = i + 50;

    int status = 0;
    waitpid(pid, &status, 0);

    for (size_t i = 0; i < PAGE_COUNT; i++) {
        EXPECT_EQ(mem[i * PAGE_SIZE], (i & 0xff));
        EXPECT_EQ(mem[(i * PAGE_SIZE) + 16], ((i + 50) & 0xff));
    }
}

TEST_CASE(fork_during_cow_page_faults)
{
    // This test case covers forking while multiple threads write to the same copy-on-write pages.
    // This used to panic the kernel if a page became copy-on-write again while a thread was handling a page fault for it.

    static constexpr size_t RACE_PAGE_COUNT = 64;
    static constexpr size_t THREAD_COUNT = 4;
    static constexpr size_t FORK_COUNT = 5000;

    auto* mem = reinterpret_cast<u32 volatile*>(mmap(nullptr, RACE_PAGE_COUNT * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem] { munmap(const_cast<u32*>(mem), RACE_PAGE_COUNT * PAGE_SIZE); };

    Atomic<bool> done { false };
    Atomic<size_t> lost_writes { 0 };

    Vector<NonnullRefPtr<Threading::Thread>> threads;
    for (size_t thread_index = 0; thread_index < THREAD_COUNT; thread_index++) {
        threads.append(Threading::Thread::construct([&, thread_index] {
            for (u32 value = 0; !done.load(AK::memory_order_acquire); value++) {
                for (size_t i = 0; i < RACE_PAGE_COUNT; i++) {
                    auto& slot = mem[(i * PAGE_SIZE) / sizeof(u32) + thread_index];
                    if (slot != value)
                        lost_writes++;
                    slot = value + 1;
                }
            }
            return 0;
        }));
        threads.last()->start();
    }

    for (size_t i = 0; i < FORK_COUNT; i++) {
        pid_t pid = fork();
        VERIFY(pid != -1);
        if (pid == 0)
            _exit(0);
        int status = 0;
        VERIFY(waitpid(pid, &status, 0) == pid);
    }

    done.store(true, AK::memory_order_release);
    for (auto& thread : threads)
        MUST(thread->join());
    EXPECT_EQ(lost_writes.load(), 0u);
}

TEST_CASE(inode_mmap_write_race)
{
    // This test case covers write page faults to inode mmaps.

    static char const* FILE_NAME = "/tmp/inode-read-fault-race-test";

    int fd = open(FILE_NAME, O_RDWR | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    VERIFY(fd != -1);

    // Note: Using ftruncate should cause this to be a sparse file, so it shouldn't take up any disk (or rather RAMFS) space.
    int rc = ftruncate(fd, AMOUNT_MEMORY);
    VERIFY(rc == 0);

    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, AMOUNT_MEMORY, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem, fd] {
        munmap(const_cast<u8*>(mem), AMOUNT_MEMORY);
        close(fd);
        unlink(FILE_NAME);
    };

    SpinningBarrier<2> barrier;

    auto thread1 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[i * PAGE_SIZE] = i;

        return 0;
    });

    auto thread2 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            mem[(i * PAGE_SIZE) + 16] = i + 50;

        return 0;
    });

    thread1->start();
    thread2->start();

    MUST(thread1->join());
    MUST(thread2->join());

    for (size_t i = 0; i < PAGE_COUNT; i++) {
        EXPECT_EQ(mem[i * PAGE_SIZE], (i & 0xff));
        EXPECT_EQ(mem[(i * PAGE_SIZE) + 16], ((i + 50) & 0xff));
    }
}

TEST_CASE(inode_mmap_read_race)
{
    // This test case covers read page faults to inode mmaps.

    static char const* FILE_NAME = "/tmp/inode-write-fault-race-test";

    int fd = open(FILE_NAME, O_RDWR | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    VERIFY(fd != -1);

    // Note: Using ftruncate should cause this to be a sparse file, so it shouldn't take up any disk (or rather RAMFS) space.
    int rc = ftruncate(fd, AMOUNT_MEMORY);
    VERIFY(rc == 0);

    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, AMOUNT_MEMORY, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem, fd] {
        munmap(const_cast<u8*>(mem), AMOUNT_MEMORY);
        close(fd);
        unlink(FILE_NAME);
    };

    SpinningBarrier<2> barrier;

    auto thread1 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            AK::taint_for_optimizer(mem[i * PAGE_SIZE]);

        return 0;
    });

    auto thread2 = Threading::Thread::construct([mem, &barrier] {
        barrier.wait();
        for (size_t i = 0; i < PAGE_COUNT; i++)
            AK::taint_for_optimizer(mem[i * PAGE_SIZE]);

        return 0;
    });

    thread1->start();
    thread2->start();

    MUST(thread1->join());
    MUST(thread2->join());
}

TEST_CASE(replace_mapping_during_page_fault)
{
    // This test case covers replacing (parts of) a region while another thread is handling a page fault in that region.
    // This used to deadlock the kernel if the faulting thread got preempted during the page fault.

    static constexpr size_t REGION_PAGE_COUNT = 64;
    static constexpr size_t REPLACED_PAGE_COUNT = 16;
    static constexpr size_t ITERATIONS = 20'000;

    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, REGION_PAGE_COUNT * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);

    ScopeGuard guard = [mem] { munmap(const_cast<u8*>(mem), REGION_PAGE_COUNT * PAGE_SIZE); };

    Atomic<bool> done { false };

    auto faulting_thread = Threading::Thread::construct([mem, &done] {
        while (!done.load(AK::memory_order_acquire)) {
            for (size_t i = 0; i < REGION_PAGE_COUNT; i++)
                mem[i * PAGE_SIZE] = i;
        }

        return 0;
    });

    faulting_thread->start();

    for (size_t i = 0; i < ITERATIONS; i++) {
        auto* address = const_cast<u8*>(mem) + ((i % (REGION_PAGE_COUNT - REPLACED_PAGE_COUNT)) * PAGE_SIZE);
        auto* result = mmap(address, REPLACED_PAGE_COUNT * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
        if (result != address) {
            FAIL("mmap failed");
            break;
        }
    }

    done.store(true, AK::memory_order_release);
    MUST(faulting_thread->join());
}

static void test_replaced_pages_are_visible_to_other_threads(size_t region_page_count, size_t first_used_page, size_t used_page_step)
{
    static constexpr u32 ITERATIONS = 50;

    size_t const size = region_page_count * PAGE_SIZE;
    auto* mem = reinterpret_cast<u32 volatile*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);
    ScopeGuard guard = [mem, size] { munmap(const_cast<u32*>(mem), size); };

    // Takes the pages that get released in every iteration, and keeps them. If they were free, the kernel would give us the same pages
    // in the next iteration, and using an old mapping wouldn't make a difference.
    size_t const used_page_count = (region_page_count - first_used_page + used_page_step - 1) / used_page_step;
    size_t const scratch_size = ITERATIONS * used_page_count * PAGE_SIZE;
    auto* scratch = reinterpret_cast<u32 volatile*>(mmap(nullptr, scratch_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(scratch != MAP_FAILED);
    ScopeGuard scratch_guard = [scratch, scratch_size] { munmap(const_cast<u32*>(scratch), scratch_size); };

    // Every page has a different value in every iteration, so that reading any old page is noticed.
    auto for_each_used_page = [&](auto callback) {
        for (size_t i = first_used_page; i < region_page_count; i += used_page_step)
            callback(mem[i * PAGE_SIZE / sizeof(u32)], static_cast<u32>(i));
    };

    // The reader keeps the pages in the TLB of its processor. It has to see the new pages as soon as the system call returns.
    Atomic<u32> generation { 0 };
    Atomic<u32> generation_seen { 0 };
    Atomic<size_t> stale_reads { 0 };
    auto reader = Threading::Thread::construct([&] {
        for (u32 seen = 0; seen < ITERATIONS;) {
            u32 current = generation.load(AK::memory_order_acquire);
            if (current == seen)
                continue;
            for_each_used_page([&](u32 volatile& value, u32 page_index) {
                if (value != ((current << 16) | page_index))
                    stale_reads++;
            });
            seen = current;
            generation_seen.store(seen, AK::memory_order_release);
        }
        return 0;
    });
    reader->start();

    for (u32 i = 1; i <= ITERATIONS; i++) {
        VERIFY(mmap(const_cast<u32*>(mem), size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) == mem);
        for (size_t page = (i - 1) * used_page_count; page < i * used_page_count; page++)
            scratch[page * PAGE_SIZE / sizeof(u32)] = 0xffffffff;
        for_each_used_page([&](u32 volatile& value, u32 page_index) { value = (i << 16) | page_index; });
        generation.store(i, AK::memory_order_release);
        while (generation_seen.load(AK::memory_order_acquire) != i) { }
    }
    MUST(reader->join());
    EXPECT_EQ(stale_reads.load(), 0u);
}

TEST_CASE(replaced_pages_are_visible_to_other_threads)
{
    // Few pages are flushed one by one.
    test_replaced_pages_are_visible_to_other_threads(8, 0, 1);
    // For a lot of pages, the whole TLB is flushed.
    test_replaced_pages_are_visible_to_other_threads(256, 0, 1);
    // Only a few pages far away from each other are used, in different page tables.
    test_replaced_pages_are_visible_to_other_threads(4096, 700, 1100);
    test_replaced_pages_are_visible_to_other_threads(4096, 4095, 1);
}

static void test_protected_pages_are_inaccessible_to_other_threads(size_t page_count)
{
    // Only try to access a few of the pages when they are inaccessible, since the kernel logs that.
    static constexpr u32 ITERATIONS = 50;
    static constexpr size_t PAGES_TO_CHECK = 8;

    size_t const size = page_count * PAGE_SIZE;
    auto* mem = reinterpret_cast<u8 volatile*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);
    ScopeGuard guard = [mem, size] { munmap(const_cast<u8*>(mem), size); };
    int pipe_fds[2];
    VERIFY(pipe2(pipe_fds, O_NONBLOCK) == 0);

    // Even steps: The reader loads all pages into the TLB of its processor. Odd steps: The pages are inaccessible.
    Atomic<u32> step { 0 };
    Atomic<u32> steps_done { 0 };
    Atomic<size_t> wrong_accesses { 0 };
    for (size_t i = 0; i < page_count; i++)
        mem[i * PAGE_SIZE] = 1;
    auto reader = Threading::Thread::construct([&] {
        for (u32 done = 0; done < ITERATIONS * 2; done++) {
            while (step.load(AK::memory_order_acquire) <= done) { }
            bool accessible = done % 2 == 0;
            for (size_t i = 0; i < page_count; i += accessible ? 1 : page_count / PAGES_TO_CHECK) {
                if (accessible) {
                    if (mem[i * PAGE_SIZE] != 1)
                        wrong_accesses++;
                } else if (write(pipe_fds[1], const_cast<u8*>(mem) + i * PAGE_SIZE, 1) != -1 || errno != EFAULT) {
                    // The kernel reads the page through the same TLB, but returns an error instead of crashing us.
                    wrong_accesses++;
                }
            }
            steps_done.store(done + 1, AK::memory_order_release);
        }
        return 0;
    });
    reader->start();
    auto run_step = [&] {
        auto current = step.fetch_add(1, AK::memory_order_acq_rel) + 1;
        while (steps_done.load(AK::memory_order_acquire) != current) { }
    };
    for (u32 i = 0; i < ITERATIONS; i++) {
        run_step();
        VERIFY(mprotect(const_cast<u8*>(mem), size, PROT_NONE) == 0);
        run_step();
        VERIFY(mprotect(const_cast<u8*>(mem), size, PROT_READ | PROT_WRITE) == 0);
    }
    MUST(reader->join());
    EXPECT_EQ(wrong_accesses.load(), 0u);
    close(pipe_fds[0]);
    close(pipe_fds[1]);
}

TEST_CASE(protected_pages_are_inaccessible_to_other_threads)
{
    test_protected_pages_are_inaccessible_to_other_threads(8);
    test_protected_pages_are_inaccessible_to_other_threads(256);
}

TEST_CASE(first_write_is_visible_to_other_threads)
{
    // The reader maps the shared zero page. It must not keep using that once another thread writes to the page.
    static constexpr size_t PAGES = 4096;
    auto* mem = reinterpret_cast<u32 volatile*>(mmap(nullptr, PAGES * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);
    ScopeGuard guard = [mem] { munmap(const_cast<u32*>(mem), PAGES * PAGE_SIZE); };

    Atomic<size_t> pages_read { 0 };
    Atomic<size_t> pages_written { 0 };
    Atomic<size_t> wrong_reads { 0 };
    // Only yield if this takes long, so that this is fast with one processor. Switching threads can flush the old mappings we are looking for.
    auto wait_for_page = [](Atomic<size_t>& page_count, size_t page_index) {
        for (size_t spins = 0; page_count.load(AK::memory_order_acquire) <= page_index; spins++) {
            if (spins > 100'000)
                sched_yield();
        }
    };
    auto reader = Threading::Thread::construct([&] {
        for (size_t i = 0; i < PAGES; i++) {
            auto& value = mem[i * PAGE_SIZE / sizeof(u32)];
            if (value != 0)
                wrong_reads++;
            pages_read.store(i + 1, AK::memory_order_release);
            wait_for_page(pages_written, i);
            if (value != 1)
                wrong_reads++;
        }
        return 0;
    });
    reader->start();
    for (size_t i = 0; i < PAGES; i++) {
        wait_for_page(pages_read, i);
        mem[i * PAGE_SIZE / sizeof(u32)] = 1;
        pages_written.store(i + 1, AK::memory_order_release);
    }
    MUST(reader->join());
    EXPECT_EQ(wrong_reads.load(), 0u);
}

TEST_CASE(system_calls_can_read_unused_memory)
{
    // The kernel is the first one to read these pages.
    static constexpr size_t SIZE = 64 * PAGE_SIZE;
    auto* mem = reinterpret_cast<u8*>(mmap(nullptr, SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(mem != MAP_FAILED);
    ScopeGuard guard = [mem] { munmap(mem, SIZE); };

    int fd = open("/tmp/unused-memory-test", O_RDWR | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    VERIFY(fd != -1);
    unlink("/tmp/unused-memory-test");
    EXPECT_EQ(write(fd, mem, SIZE), static_cast<ssize_t>(SIZE));
    auto buffer = MUST(ByteBuffer::create_uninitialized(SIZE));
    EXPECT_EQ(pread(fd, buffer.data(), SIZE, 0), static_cast<ssize_t>(SIZE));
    EXPECT_EQ(memcmp(buffer.data(), mem, SIZE), 0);
    EXPECT_EQ(buffer[0], 0u);
    close(fd);

    // Comparing the value of a futex also happens in the kernel.
    auto* word = reinterpret_cast<u32*>(mmap(nullptr, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    VERIFY(word != MAP_FAILED);
    errno = 0;
    EXPECT_EQ(futex_wait(word, 1, nullptr, CLOCK_MONOTONIC, false), -1);
    EXPECT_EQ(errno, EAGAIN);
    munmap(word, PAGE_SIZE);
}
