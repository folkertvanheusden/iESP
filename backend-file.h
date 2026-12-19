#include <cstdint>
#include <optional>
#include <string>

#include "backend.h"


class backend_file : public backend
{
private:
	const std::string filename;
	int               fd       { -1 };
#if defined(__MINGW32__)
	// because mingw does not do pread/pwrite and multiple threads can access backend_file
	std::mutex        io_lock;
#endif
	uint64_t          size_in_blocks { };

public:
	backend_file(const std::string & filename);
	virtual ~backend_file();

	bool begin() override;

	std::string get_serial()         const override;
	uint64_t    get_size_in_blocks() const override;
	uint64_t    get_block_size()     const override;

	bool sync() override;

	bool write   (const uint64_t block_nr, const uint32_t n_blocks, const uint8_t *const data) override;
	bool trim    (const uint64_t block_nr, const uint32_t n_blocks                           ) override;
	bool read    (const uint64_t block_nr, const uint32_t n_blocks,       uint8_t *const data) override;
	backend::cmpwrite_result_t cmpwrite(const uint64_t block_nr, const uint32_t n_blocks, const uint8_t *const data_write, const uint8_t *const data_compare) override;
};
