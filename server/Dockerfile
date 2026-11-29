FROM python:3.13-slim
COPY hozon_server.py /app/hozon_server.py
USER 1000:1000
ENV PYTHONUNBUFFERED=1
CMD ["python3", "/app/hozon_server.py"]
