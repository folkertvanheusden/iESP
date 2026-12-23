#include "com.h"
#include "utils.h"


class com_client_sockets : public com_client
{
private:
	const int               fd   { -1      };

public:
	com_client_sockets(const int fd, std::atomic_bool *const stop);
	virtual ~com_client_sockets();

	std::string get_local_address() const override;
	std::string get_endpoint_name() const override;

	sock_result_t recv(uint8_t *const to,         const size_t n) override;
	sock_result_t send(const uint8_t *const from, const size_t n) override;
};

class com_sockets : public com
{
private:
	std::string             listen_ip;
	const int               listen_port;
	int                     listen_fd   { -1 };

public:
	com_sockets(const std::string & listen_ip, const int listen_port, std::atomic_bool *const stop);
	virtual ~com_sockets();

	bool begin() override;

	std::string get_local_address() const override { return myformat("%s:%d", listen_ip.c_str(), listen_port); }

	com_client *accept() override;
};
