# CocoServe adds only its source and binaries to an existing development image.
#
# Pass a local TensorFlow/MLU image with
# --build-arg BASE_IMAGE=<image:tag>. The non-runnable scratch fallback avoids
# an accidental registry pull when the argument is omitted. No package manager
# or network access is used by this Dockerfile.
ARG BASE_IMAGE=scratch
FROM ${BASE_IMAGE}

ARG COCOSERVE_WORKDIR=/workspace/cocoserve
ARG COCOSERVE_BUILD_JOBS=8

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1

WORKDIR ${COCOSERVE_WORKDIR}
COPY . .

RUN python3 artifact.py --jobs "${COCOSERVE_BUILD_JOBS}" build \
    && python3 artifact.py test --skip-build

CMD ["python3", "artifact.py", "quick", "--skip-build"]
