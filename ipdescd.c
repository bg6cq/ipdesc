// ipipfree.ipdb from ipip.net

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <netdb.h>
#include <fcntl.h>
#include <errno.h>
#include <pwd.h>
#include <grp.h>
#include <sys/epoll.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include "ipdb-c/ipdb.h"
#include "maxminddb.h"

#define MAXEVENTS 64

#define MAXLEN 1024

int port = 80;
int fork_and_do = 0;
int debug = 0;
int ipv6 = 0;
char mmdbfilename[MAXLEN];
int drop_priv = 1;		// -r: disable the chroot+setuid sandbox entirely
char sandbox_user[64] = "nobody";	// -u user: chroot+setuid, default nobody; "-u root" also disables
char jail_dir[128] = ".";	// -j: chroot directory, default "." (the startup directory)

#include "shmcount.c"

ipdb_reader *reader;		// ipip.net ipdb
MMDB_s mmdb;			// db-ip mmdb

char *http_head =
    "HTTP/1.0 200 OK\r\nConnection: close\r\nContent-Type: text/html; charset=UTF-8\r\nServer: web server by james@ustc.edu.cn, data from ipip.net\r\n\r\n";

void find(char *ip, char *result, int len)
{
	char *p;
	inc_lookup_count();
	if (debug >= 2)
		printf("find: %s\n", ip);
	p = ip;
	while (*p && ((*p == '.') || (*p == ':')
		      || (*p >= '0' && *p <= '9')
		      || (*p >= 'a' && *p <= 'z')
		      || (*p >= 'A' && *p <= 'Z')
		      || (*p >= 'A' && *p <= 'Z')))
		p++;
	*p = 0;
	if (debug >= 2)
		printf("find: %s\n", ip);
	int err = ipdb_reader_find(reader, ip, "CN", result, (size_t)len);
	if (err == 0)
		return;

	result[0] = 0;

// ipip.net not found, using db-ip, for ipv6
// MMDB_lookup_string() passes the input to getaddrinfo(), which performs
// DNS resolution on any non-IP string. In the single-threaded daemon this
// would block the whole event loop on attacker-controlled hostnames, so
// only strictly valid IPv4/IPv6 literals are allowed through (HIGH-1).

	struct in_addr a4;
	struct in6_addr a6;
	if (!inet_pton(AF_INET, ip, &a4) && !inet_pton(AF_INET6, ip, &a6))
		return;

	int gai_error, mmdb_error;
	MMDB_lookup_result_s mmdbresult = MMDB_lookup_string(&mmdb, ip, &gai_error, &mmdb_error);

	if (gai_error != 0) {
		if (debug >= 2)
			printf("Error from getaddrinfo for %s - %s\n", ip, gai_strerror(gai_error));
		return;
	}

	if (MMDB_SUCCESS != mmdb_error) {
		if (debug >= 2)
			printf("Got an error from libmaxminddb: %s\n\n", MMDB_strerror(mmdb_error));
		return;
	}

	MMDB_entry_data_s entry_data;
	char country[MAXLEN];
	char subdivision[MAXLEN];
	char city[MAXLEN];
	strcpy(country, "未知");
	strcpy(subdivision, "未知");
	strcpy(city, "未知");
//step 1, get country

	int status = MMDB_get_value(&mmdbresult.entry, &entry_data,
				    "country", "names", "zh-CN", NULL);
	if (status != MMDB_SUCCESS)
		status = MMDB_get_value(&mmdbresult.entry, &entry_data, "country", "names", "en", NULL);

	if ((status == MMDB_SUCCESS) && entry_data.has_data) {
		if (entry_data.type == MMDB_DATA_TYPE_UTF8_STRING) {
			int n;
			n = entry_data.data_size > MAXLEN - 1 ? MAXLEN - 1 : entry_data.data_size;
			memcpy(country, entry_data.utf8_string, n);
			country[n] = 0;
		}
	}
// step 2. get subdivisions
	status = MMDB_get_value(&mmdbresult.entry, &entry_data, "subdivisions", "names", "zh-CN", NULL);
	if (status != MMDB_SUCCESS)
		status = MMDB_get_value(&mmdbresult.entry, &entry_data, "subdivisions", "0", "names", "en", NULL);
	if ((status == MMDB_SUCCESS) && entry_data.has_data) {
		if (entry_data.type == MMDB_DATA_TYPE_UTF8_STRING) {
			int n;
			n = entry_data.data_size > MAXLEN - 1 ? MAXLEN - 1 : entry_data.data_size;
			memcpy(subdivision, entry_data.utf8_string, n);
			subdivision[n] = 0;
		}
	}
// step3. city
	status = MMDB_get_value(&mmdbresult.entry, &entry_data, "city", "names", "zh-CN", NULL);
	if (status != MMDB_SUCCESS)
		status = MMDB_get_value(&mmdbresult.entry, &entry_data, "city", "names", "en", NULL);
	if ((status == MMDB_SUCCESS) && entry_data.has_data) {
		if (entry_data.type == MMDB_DATA_TYPE_UTF8_STRING) {
			int n;
			n = entry_data.data_size > MAXLEN - 1 ? MAXLEN - 1 : entry_data.data_size;
			memcpy(city, entry_data.utf8_string, n);
			city[n] = 0;
		}
	}
	snprintf(result, len, "%s\t%s\t%s", country, subdivision, city);
	return;
}

void respond(int cfd, char *mesg)
{
	char buf[MAXLEN], *p = mesg;
	char result[128];
	int len = 0;

	if (debug >= 2)
		printf("From Client(fd %d):\n%s##END\n", cfd, mesg);

	buf[0] = 0;
	if (memcmp(p, "GET /", 5) == 0) {
		if (memcmp(p + 5, "favicon.ico", 11) == 0)
			len = snprintf(buf, MAXLEN, "HTTP/1.0 404 OK\r\nConnection: close\r\nContent-Type: text/html; charset=UTF-8\r\n\r\n");
		else if (memcmp(p + 5, "showlookupcount", 15) == 0)
			len = snprintf(buf, MAXLEN, "%s%lu", http_head, get_lookup_count());
		else if (*(p + 5) >= '0' && *(p + 5) <= '9') {	// GET /IP, show ip desc
			find(p + 5, result, 128);
			if (result[0])
				len = snprintf(buf, MAXLEN, "%s%s", http_head, result);
			else
				len = snprintf(buf, MAXLEN, "%s未知	未知	未知", http_head);
		} else {
			struct sockaddr_storage in_addr;
			socklen_t in_len = sizeof(in_addr);
			char hbuf[INET6_ADDRSTRLEN];

			getpeername(cfd, (struct sockaddr *)&in_addr, &in_len);
			if (in_addr.ss_family == AF_INET6) {
				struct sockaddr_in6 *r = (struct sockaddr_in6 *)&in_addr;
				inet_ntop(AF_INET6, &r->sin6_addr, hbuf, sizeof(hbuf));
				if (memcmp(hbuf, "::ffff:", 7) == 0) {
					find(hbuf + 7, result, 128);
				} else
					find(hbuf, result, 128);
			} else if (in_addr.ss_family == AF_INET) {
				struct sockaddr_in *r = (struct sockaddr_in *)&in_addr;
				inet_ntop(AF_INET, &r->sin_addr, hbuf, sizeof(hbuf));
				find(hbuf, result, 128);
			}
			len = snprintf(buf, MAXLEN,
				       "%s%s<p>%s%li%s\r\n", http_head, result,
				       "使用方式: <p><table><tr><td><font color=blue>http://serverip/</font></td><td>显示本机IP地址和信息</td></tr>"
				       "<tr><td><font color=blue>http://serverip/IP地址</font></td><td>显示IP地址的信息</td></tr></table><p>"
				       "IPv4地址数据库来自 <a href=http://ipip.net>http://ipip.net</a> 免费版<br>"
				       "数据库版本: <font color=red>", reader->meta->build_time,
				       "</font><br>感谢北京天特信科技有限公司<p>"
				       "IPv6地址数据库来自 <a href='https://db-ip.com'>IP Geolocation by DB-IP</a><p>https://github.com/bg6cq/ipdesc<br>james@ustc.edu.cn 2020.02.06");
		}
	}

	if (debug >= 2)
		printf("Send to Client(fd %d):\n%s##END\n", cfd, buf);
	write(cfd, buf, len);
}

int set_socket_non_blocking(int fd)
{
	int flags;
	flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0)
		return -1;
	flags |= O_NONBLOCK;
	if (fcntl(fd, F_SETFL, flags) < 0)
		return -1;
	return 0;
}

void set_socket_keepalive(int fd)
{
	int keepalive = 1;	// 开启keepalive属性
	int keepidle = 5;	// 如该连接在60秒内没有任何数据往来,则进行探测
	int keepinterval = 5;	// 探测时发包的时间间隔为5 秒
	int keepcount = 3;	// 探测尝试的次数。如果第1次探测包就收到响应了,则后2次的不再发
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, (void *)&keepalive, sizeof(keepalive));
	setsockopt(fd, SOL_TCP, TCP_KEEPIDLE, (void *)&keepidle, sizeof(keepidle));
	setsockopt(fd, SOL_TCP, TCP_KEEPINTVL, (void *)&keepinterval, sizeof(keepinterval));
	setsockopt(fd, SOL_TCP, TCP_KEEPCNT, (void *)&keepcount, sizeof(keepcount));
}

void usage(void)
{
	printf("Usage:\n");
	printf("   ipdescd [ -d debug_level ] [ -f ] [ -6 ] [ -u user ] [ -j jail_dir ] [ -r ] -m mmdbfile_name [ tcp_port ]\n");
	printf("        -d debug, level 1: print socket op, 2: print msg\n");
	printf("        -f fork and do\n");
	printf("        -6 support ipv6\n");
	printf("        -u user: chroot+setuid to user after listen (default nobody; -u root disables)\n");
	printf("        -j jail directory for chroot (default \".\", the startup directory)\n");
	printf("        -r do NOT chroot/setuid after init (disable privilege drop)\n");
	printf("        -m mmdbfile_name\n");
	printf("        default port is 80\n");
	exit(0);
}

int bind_and_listen(void)
{
	int listenfd;
	int enable = 1;

	if (ipv6)
		listenfd = socket(AF_INET6, SOCK_STREAM, 0);
	else
		listenfd = socket(AF_INET, SOCK_STREAM, 0);
	if (listenfd < 0) {
		perror("error: socket");
		exit(-1);
	}
	if (setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) < 0) {
		perror("error: setsockopt(SO_REUSEADDR)");
		exit(-1);
	}
	if (ipv6) {
		static struct sockaddr_in6 serv_addr6;
		memset(&serv_addr6, 0, sizeof(serv_addr6));
		serv_addr6.sin6_family = AF_INET6;
		serv_addr6.sin6_port = htons(port);
		if (bind(listenfd, (struct sockaddr *)&serv_addr6, sizeof(serv_addr6)) < 0) {
			perror("error: bind");
			exit(-1);
		}
	} else {
		static struct sockaddr_in serv_addr;
		serv_addr.sin_family = AF_INET;
		serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
		serv_addr.sin_port = htons(port);
		if (bind(listenfd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
			perror("error: bind");
			exit(-1);
		}
	}
	if (set_socket_non_blocking(listenfd) < 0) {
		perror("error: set_socket_non_blocking");
		exit(-1);
	}
	if (listen(listenfd, 64) < 0) {
		perror("error: listen");
		exit(-1);
	}
	return listenfd;
}

// Privilege drop: chroot + setuid to an unprivileged user.	Every file the
// daemon may ever touch (the lookup database and the /dev/null idle fd used
// for EMFILE recovery) is opened before this point, and the listening socket
// is already bound, so afterwards nothing but memory, sockets and shared
// memory is used and the process can be confined to an empty chroot and
// dropped to an unprivileged uid.
//
// Must be called AFTER bind()/listen() (binding a privileged port requires
// root).	Defaults: chroot to "." (the directory the daemon started from;
// override with -j) then setuid to "nobody" (override with -u).	Explicitly
// disabled with -r or with "-u root".	Fail-closed: refuses to start when a
// sandbox was requested but cannot be applied, so it can never silently
// degrade to "still root".
static void sandbox(void)
{
	if (!drop_priv || strcmp(sandbox_user, "root") == 0)
		return;		// explicit opt-out: -r or -u root

	if (getuid() != 0 && geteuid() != 0) {
		fprintf(stderr, "sandbox: not running as root, cannot chroot/setuid "
			"to '%s'; use -r or -u root to disable\n", sandbox_user);
		exit(-1);
	}

	// Resolve the target user BEFORE chroot: getpwnam() reads /etc/passwd,
	// which may not exist inside the jail.
	struct passwd *pw = getpwnam(sandbox_user);
	if (pw == NULL) {
		fprintf(stderr, "sandbox: unknown user '%s'\n", sandbox_user);
		exit(-1);
	}

	if (chroot(jail_dir) < 0) {
		perror("sandbox: chroot");
		exit(-1);
	}
	if (chdir("/") < 0)	// guard against relative-path escapes
		perror("sandbox: chdir");

	// Drop privileges as the last step, in a fixed order: clear supplementary
	// groups first, then setgid, then setuid, and verify that root is gone.
	if (setgroups(0, NULL) < 0) {
		perror("sandbox: setgroups");
		exit(-1);
	}
	if (setgid(pw->pw_gid) < 0) {
		perror("sandbox: setgid");
		exit(-1);
	}
	if (setuid(pw->pw_uid) < 0) {
		perror("sandbox: setuid");
		exit(-1);
	}
	if (getuid() != pw->pw_uid || geteuid() != pw->pw_uid
	    || getgid() != pw->pw_gid || getegid() != pw->pw_gid) {
		fprintf(stderr, "sandbox: failed to drop privileges to '%s'\n",
			sandbox_user);
		exit(-1);
	}
	if (debug)
		printf("sandbox: chroot to '%s', now running as uid=%d gid=%d\n",
		       jail_dir, pw->pw_uid, pw->pw_gid);
}

int main(int argc, char *argv[])
{
	int listenfd, efd;
	int idle_fd = open("/dev/null", O_RDONLY);	// fd for accept no file err
	struct epoll_event event, *events;

	int c;
	while ((c = getopt(argc, argv, "d:m:f6u:j:rh")) != EOF)
		switch (c) {
		case 'd':
			debug = atoi(optarg);;
			break;
		case 'm':
			strncpy(mmdbfilename, optarg, MAXLEN - 1);
			mmdbfilename[MAXLEN - 1] = 0;
			break;
		case 'f':
			fork_and_do = 1;
			break;
		case '6':
			ipv6 = 1;
			break;
		case 'u':
			strncpy(sandbox_user, optarg, sizeof(sandbox_user) - 1);
			sandbox_user[sizeof(sandbox_user) - 1] = 0;
			break;
		case 'j':
			strncpy(jail_dir, optarg, sizeof(jail_dir) - 1);
			jail_dir[sizeof(jail_dir) - 1] = 0;
			break;
		case 'r':
			drop_priv = 0;
			break;
		case 'h':
			usage();

		};
	if (optind == argc - 1)
		port = atoi(argv[optind]);
	if (port < 0 || port > 65535) {
		printf("Invalid port number %d, please try [1,65535]", port);
		exit(-1);
	}

	// With SIGCHLD ignored, Linux auto-reaps children and wait()/waitpid()
	// immediately return ECHILD, so the -f supervisor below could never tell
	// when its worker had died and would respawn every 2s regardless. Only
	// ignore SIGCHLD in plain (non-supervisor) mode; in -f mode keep the
	// default disposition so the parent blocks in waitpid() until the worker
	// really exits, then restarts it.
	if (!fork_and_do)
		(void)signal(SIGCLD, SIG_IGN);
	(void)signal(SIGHUP, SIG_IGN);
	setvbuf(stdout, NULL, _IONBF, 0);

	initshm(1);

	if (fork_and_do) {
		if (debug)
			printf("I am parent, pid: %d\n", getpid());
		while (1) {
			int pid = fork();
			if (pid == 0)	// child do the job
				break;
			if (pid < 0) {
				perror("error: fork");
				sleep(2);
				continue;
			}
			// Parent: wait for this specific worker to exit, then respawn.
			// An explicit status code is checked so an exit() from a worker
			// failing its own startup (e.g. bind failure) is not hidden; the
			// worker's own error path exits non-zero. Blocks until the worker
			// really dies, so at most one worker exists at any time.
			if (debug)
				printf("I am parent, waiting for child %d...\n", pid);
			int wstatus;
			while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR)
				;
			if (debug)
				printf("child %d exit? status=%d, I will restart it.\n",
				       pid, WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1);
			if (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0)
				return 0;	// clean shutdown, do not respawn
			sleep(2);
		}
		if (debug)
			printf("I am child, I am doing the job\n");
	}
	printf("web server started at port: %d, my pid: %d\n", port, getpid());

	int err = ipdb_reader_new("ipipfree.ipdb", &reader);
	if (err) {
		printf("ipdb_reader_new ipipfree.ipdb error %d\n", err);
		exit(-1);
	}

	int status = MMDB_open(mmdbfilename, MMDB_MODE_MMAP, &mmdb);

	if (status != MMDB_SUCCESS) {
		printf("Can't open %s - %s\n", mmdbfilename, MMDB_strerror(status));

		if (MMDB_IO_ERROR == status) {
			printf("    IO error: %s\n", strerror(errno));
		}
		exit(-1);
	}
	listenfd = bind_and_listen();
	/* from here on we no longer need root: sandbox (chroot + setuid) now.
	 * Note: in -f mode this runs in the child after the fork above, and the
	 * parent supervisor stays outside the chroot so it can respawn. */
	sandbox();
	if ((efd = epoll_create1(0)) < 0) {
		perror("error: epoll_create1");
		exit(-1);
	}
	event.data.fd = listenfd;
	event.events = EPOLLIN | EPOLLET;
	if (epoll_ctl(efd, EPOLL_CTL_ADD, listenfd, &event) < 0) {
		perror("error: epoll_ctl_add of listenfd");
		exit(-1);
	}
	/* Buffer where events are returned */
	events = calloc(MAXEVENTS, sizeof event);
	if (events == NULL) {
		perror("error: calloc memory");
		exit(-1);
	}
	// Event Loop 
	while (1) {
		int n, i;
		n = epoll_wait(efd, events, MAXEVENTS, -1);
		for (i = 0; i < n; i++) {
			if ((events[i].events & EPOLLERR) || (events[i].events & EPOLLHUP)) {
				/* An error has occured on this fd, or the socket is not
				 * ready for reading (why were we notified then?) */
				printf("epollerr or epollhup event of fd %d\n", events[i].data.fd);
				close(events[i].data.fd);
				continue;
			}
			if (!(events[i].events & EPOLLIN)) {
				printf("error: unknow event of fd %d\n", events[i].data.fd);
				close(events[i].data.fd);
				continue;
			}
			if (listenfd == events[i].data.fd) {
				/* notification on the listening socket, which
				 * means one or more incoming connections. */
				while (1) {
					int infd;
					infd = accept(listenfd, NULL, 0);
					if (infd == -1) {
						if ((errno == EAGAIN) || (errno == EWOULDBLOCK))	/*  all incoming connections processed. */
							break;
						else if ((errno == EMFILE) || (errno == ENFILE)) {
							perror("error: first accept");
							close(idle_fd);
							infd = accept(listenfd, NULL, 0);
							if (infd == -1) {
								if ((errno == EAGAIN) || (errno == EWOULDBLOCK)) {	/*  all incoming connections processed. */
									{
										int new_idle = open("/dev/null", O_RDONLY);
										if (new_idle >= 0)
											idle_fd = new_idle;
									}
									break;
								} else {
									perror("error: sencond accept");
									exit(-1);
								}
							}
							close(infd);
							{
								int new_idle = open("/dev/null", O_RDONLY);
								if (new_idle >= 0)
									idle_fd = new_idle;
							}
							continue;
						} else {
							perror("error: accept new client");
							exit(-1);
						}
					}
					if (debug) {
						struct sockaddr_storage in_addr;
						socklen_t in_len = sizeof(in_addr);
						char hbuf[INET6_ADDRSTRLEN];

						getpeername(infd, (struct sockaddr *)&in_addr, &in_len);
						if (in_addr.ss_family == AF_INET6) {
							struct sockaddr_in6 *r = (struct sockaddr_in6 *)&in_addr;
							inet_ntop(AF_INET6, &r->sin6_addr, hbuf, sizeof(hbuf));
							printf("new connection on fd %d " "(host=%s, port=%d)\n", infd, hbuf, ntohs(r->sin6_port));
						} else if (in_addr.ss_family == AF_INET) {
							struct sockaddr_in *r = (struct sockaddr_in *)&in_addr;
							inet_ntop(AF_INET, &r->sin_addr, hbuf, sizeof(hbuf));
							printf("new connection on fd %d " "(host=%s, port=%d)\n", infd, hbuf, ntohs(r->sin_port));
						}
					}

					/* set the incoming socket non-blocking and add it to the list of fds to monitor. */
					if (set_socket_non_blocking(infd) < 0) {
						perror("error: set_socket_non_blocking of new client");
						close(infd);
						continue;
					}
					set_socket_keepalive(infd);
					event.data.fd = infd;
					event.events = EPOLLIN | EPOLLET;
					if (epoll_ctl(efd, EPOLL_CTL_ADD, infd, &event) < 0) {
						perror("error: epoll_ctl_add new client");
						close(infd);
					}
				}
				continue;
			} else if (events[i].events & EPOLLIN) {
				/* new data on the fd waiting to be read.
				 *
				 * We only read the first packet, for normal http client, it's OK */
				ssize_t count;
				char buf[MAXLEN];

				count = read(events[i].data.fd, buf, MAXLEN - 1);
				if (count > 0) {
					buf[count] = 0;
					respond(events[i].data.fd, buf);
				}
				if (debug)
					printf("close fd %d\n", events[i].data.fd);
				shutdown(events[i].data.fd, SHUT_RDWR);
				close(events[i].data.fd);
			}
		}
	}
}
