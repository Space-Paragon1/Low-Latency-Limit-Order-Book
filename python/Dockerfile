# The demo's Python services: the market data dashboard (the default
# command) and the trading bots.  See docker-compose.yml.
#
#   docker build -t lob-python python
#   docker run --rm -p 8080:8080 -p 30001:30001/udp lob-python
FROM python:3.12-slim

ENV PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1 PYTHONPATH=/app
WORKDIR /app
COPY lobclient ./lobclient
RUN useradd --system --no-create-home lob
USER lob

EXPOSE 8080/tcp 30001/udp
CMD ["python", "-m", "lobclient.dashboard", "--md-bind", "0.0.0.0", "--md-port", "30001", "--http", "0.0.0.0:8080"]
