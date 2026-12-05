FROM scratch
ADD ipipfree.ipdb /
ADD dbip-city-lite-2026-06.mmdb /
ADD ipdescd /
CMD ["/ipdescd", "-m", "/dbip-city-lite-2026-06.mmdb", "-f", "-u", "root"]

EXPOSE 80

LABEL maintainer="james@ustc.edu.cn"
LABEL ipip.net="20180318"
