package com.paystream;

import org.springframework.boot.SpringApplication;
import org.springframework.boot.autoconfigure.SpringBootApplication;
import org.springframework.boot.autoconfigure.condition.ConditionalOnProperty;
import org.springframework.context.annotation.Configuration;
import org.springframework.scheduling.annotation.EnableScheduling;

@SpringBootApplication
public class PaystreamApplication {

    public static void main(String[] args) {
        SpringApplication.run(PaystreamApplication.class, args);
    }

    @Configuration
    @EnableScheduling
    @ConditionalOnProperty(name = "paystream.worker.enabled", havingValue = "true")
    static class WorkerSchedulingConfig {
    }
}
