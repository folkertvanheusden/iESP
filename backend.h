#pragma once
#include <cstdint>
#if !(defined(ARDUINO) || defined(TEENSY4_1))
#include <array>
#include <mutex>
#endif
#include <set>
#include <string>


#if defined(ESP32)
#define N_BACKEND_LOCKS 4
#define LOCK_SPREADER 3
#else
#define N_BACKEND_LOCKS 131
#define LOCK_SPREADER 31
#endif

struct backend_stats_t {
	uint64_t bytes_read;
	uint64_t n_reads;
	uint64_t bytes_written;
	uint64_t n_writes;
	uint64_t n_syncs;
	uint64_t n_trims;
	uint32_t io_wait;  // total, in uS
	uint32_t io_wait_ticks;  // updated by maintenance_thread
};

class backend
{
protected:
	const std::string identifier;
	backend_stats_t   bs            {   };
	uint64_t          ts_last_acces { 0 };

#if !(defined(ARDUINO) || defined(TEENSY4_1) || defined(RP2040W))
	std::array<std::mutex, N_BACKEND_LOCKS> locks;
#endif

	std::array<bool, N_BACKEND_LOCKS> lock_range  (const uint64_t block_nr, const uint32_t block_n       );
	void                              unlock_range(const std::array<bool, N_BACKEND_LOCKS> & locked_locks);

public:
	backend(const std::string & identifier);
	virtual ~backend();

	virtual bool        begin() = 0;

	virtual std::string get_serial()         const = 0;
	virtual uint64_t    get_size_in_blocks() const = 0;
	virtual uint64_t    get_block_size()     const = 0;

	// mainly for thin provisioning
	virtual uint8_t     get_free_space_percentage();

	virtual std::pair<uint64_t, uint32_t> get_idle_state();

	virtual bool        sync() = 0;

	void                get_and_reset_stats(backend_stats_t *const target);

	enum cmpwrite_result_t { CWR_OK, CWR_MISMATCH, CWR_READ_ERROR, CWR_WRITE_ERROR };

	virtual bool prefetch(const uint64_t block_nr, const uint32_t n_blocks                           ) { return true; }
	virtual bool write   (const uint64_t block_nr, const uint32_t n_blocks, const uint8_t *const data) = 0;
	virtual bool trim    (const uint64_t block_nr, const uint32_t n_blocks                           ) = 0;
	virtual bool read    (const uint64_t block_nr, const uint32_t n_blocks,       uint8_t *const data) = 0;
	virtual backend::cmpwrite_result_t cmpwrite(const uint64_t block_nr, const uint32_t n_blocks, const uint8_t *const data_write, const uint8_t *const data_compare) = 0;
};
