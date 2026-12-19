#include <cstring>

#include "backend.h"
#include "log.h"
#include "random.h"
#include "utils.h"


backend::backend(const std::string & identifier): identifier(identifier)
{
	ts_last_acces = get_micros();
}

backend::~backend()
{
}

void backend::get_and_reset_stats(backend_stats_t *const target)
{
	memcpy(target, &bs,  sizeof bs);
	memset(&bs,    0x00, sizeof bs);
}

std::pair<uint64_t, uint32_t> backend::get_idle_state()
{
	return { ts_last_acces, 500000 };
}

uint8_t backend::get_free_space_percentage()
{
	auto     block_size  = get_block_size();
	auto     size        = get_size_in_blocks();
	uint64_t th100       = size / 100;
	uint8_t  empty_count = 0;

	if (th100 == 0)
		return 0;

	uint8_t  *buffer = new uint8_t[block_size]();
	uint8_t  *empty  = new uint8_t[block_size]();

	for(int i=0; i<100; i++) {
		uint64_t block_nr = 0;

		// random, in case a filesystem or whatever places static data at every xth position
		uint64_t rnd = 0;
		if (my_getrandom(&rnd, sizeof rnd) == false) {
			DOLOG(logging::ll_error, "random", identifier, "random generator returned an error");
			empty_count = 0;
			break;
		}
		block_nr = rnd % size;

		auto rc = read(block_nr, 1, buffer);
		if (rc == false) {
			empty_count = 0;
			break;
		}

		if (memcmp(buffer, empty, block_size) == 0)
			empty_count++;
	}

	delete [] buffer;
	delete [] empty;

	return empty_count;
}

std::array<bool, N_BACKEND_LOCKS> backend::lock_range(const uint64_t block_nr, const uint32_t block_n)
{
#if defined(ARDUINO) || defined(TEENSY4_1) || defined(RP2040W)
	return { };  // no-op
#else
	std::array<bool, N_BACKEND_LOCKS> indexes { };

	for(uint64_t i=block_nr; i<block_nr + block_n; i++)
		indexes[size_t((i * LOCK_SPREADER) % N_BACKEND_LOCKS)] = true;

	for(size_t i=0; i<N_BACKEND_LOCKS; i++) {
		if (indexes[i])
			locks[i].lock();
	}

	return indexes;
#endif
}

void backend::unlock_range(const std::array<bool, N_BACKEND_LOCKS> & locked_locks)
{
#if defined(ARDUINO) || defined(TEENSY4_1) || defined(RP2040W)
	// no-op
#else
	for(size_t i=0; i<N_BACKEND_LOCKS; i++) {
		if (locked_locks[i])
			locks[i].unlock();
	}
#endif
}
