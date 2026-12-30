FROM python:3.12-slim
WORKDIR /app
RUN pip install --no-cache-dir --upgrade aiohttp "pylamarzocco>=2.6.0"
COPY server.py .
EXPOSE 8144
CMD ["python", "server.py"]
