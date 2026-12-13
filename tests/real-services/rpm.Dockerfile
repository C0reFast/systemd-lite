ARG BASE_IMAGE
FROM ${BASE_IMAGE}
RUN dnf install -y nginx httpd && dnf clean all
