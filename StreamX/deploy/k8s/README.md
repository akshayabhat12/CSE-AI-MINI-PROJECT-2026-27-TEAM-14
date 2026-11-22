# Deploying StreamX on Kubernetes (untested on a real cluster - see limits below)
1. `docker build -t YOUR_REGISTRY/streamx:v5 . && docker push YOUR_REGISTRY/streamx:v5`
2. Edit `streamx.yaml`: image name, Secret values.
3. `kubectl apply -f deploy/k8s/streamx.yaml` ; `kubectl get pods -w`
4. Local try-out: `kind create cluster` or `minikube start --addons ingress`, load the image with `kind load docker-image` / `minikube image load`.
5. Load test from outside: `loadgen --host <ingress-ip> --port 80 --clients 200 --gold 50 --load-key <key>`
6. HA check: `kubectl delete pod streamx-1` while loadgen runs; viewers on other pods are unaffected, the pod returns in seconds.

## What is covered
Several replicas on different nodes, readiness/liveness/startup probes, drain on shutdown (preStop + 45 s grace), PodDisruptionBudget,
CPU autoscaling 3-12 pods, sticky cookie at the Ingress, secrets from a Secret, `/internal/*` hidden from the public.

## Limits that remain (real HA needs these)
- Users and metrics are in a per-pod SQLite file, and login sessions are in memory per pod. Sticky cookies keep a viewer on one pod,
  but an account registered on pod A does not exist on pod B, and a pod restart logs its viewers out.
  Fix: move users/sessions/metrics to a shared database (PostgreSQL), or use signed tokens + shared user store.
- Uploaded videos land in one pod's `media/`; use shared object storage for the library.
- CPU is a rough autoscaling signal; scaling on queue wait needs a Prometheus metrics endpoint.
- Each pod has its own chunk cache (the peer-lookup cache is not built yet).
