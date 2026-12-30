FROM python:3.13-slim
WORKDIR /app
RUN pip install --no-cache-dir aiohttp pylamarzocco
COPY server.py .
EXPOSE 8144
CMD ["python", "server.py"]
