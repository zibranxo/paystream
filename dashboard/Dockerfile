FROM node:20-alpine AS build
WORKDIR /app

COPY package.json package-lock.json* ./
RUN npm ci

COPY tsconfig.json index.html vite.config.ts tailwind.config.ts postcss.config.js ./
COPY src ./src

ARG VITE_GATEWAY_URL=http://localhost:3000
ARG VITE_API_KEY=sk_test_m01_alpha_secret_12345
ENV VITE_GATEWAY_URL=$VITE_GATEWAY_URL
ENV VITE_API_KEY=$VITE_API_KEY

RUN npm run build

FROM nginx:1.27-alpine AS runtime
COPY --from=build /app/dist /usr/share/nginx/html
RUN printf 'server {\n  listen 5173;\n  location / {\n    root /usr/share/nginx/html;\n    index index.html;\n    try_files $uri $uri/ /index.html;\n  }\n}\n' > /etc/nginx/conf.d/default.conf
EXPOSE 5173
CMD ["nginx", "-g", "daemon off;"]
