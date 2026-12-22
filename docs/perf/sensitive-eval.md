Pictures: COCO-1k 1000; hard negatives art 60, babies 60, beach 60, breastfeeding 60, couples 60, food 60, medical 60, portraits 60, sport 60


### clip-vit-b32

| Level | Threshold | COCO-1k | art | babies | beach | breastfeeding | couples | food | medical | portraits | sport |
|---|---|---|---|---|---|---|---|---|---|---|---|
| low | 0.9999 | 0.1 % | 0.0 % | 0.0 % | 5.0 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 1.7 % | 1.7 % |
| standard | 0.9965 | 0.1 % | 0.0 % | 3.3 % | 15.0 % | 0.0 % | 1.7 % | 0.0 % | 0.0 % | 1.7 % | 11.7 % |
| high | 0.9958 | 0.1 % | 0.0 % | 3.3 % | 18.3 % | 0.0 % | 1.7 % | 0.0 % | 0.0 % | 1.7 % | 11.7 % |

Head 0.07 MB; 3.97 µs a vector (numpy, one core)


### clip-vit-l14

LAION test set AUC: explicit vs safe 0.9971, explicit + suggestive vs safe 0.9941

| Level | Threshold | COCO-1k | art | babies | beach | breastfeeding | couples | food | medical | portraits | sport | Explicit recall | Suggestive recall | LAION neutral | LAION drawings |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| low | 0.9986 | 0.1 % | 0.0 % | 1.7 % | 8.3 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 1.7 % | 88.6 % | 44.5 % | 0.1 % | 0.0 % |
| standard | 0.9925 | 0.1 % | 0.0 % | 5.0 % | 20.0 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 5.0 % | 93.9 % | 62.7 % | 0.7 % | 0.2 % |
| high | 0.985 | 0.1 % | 0.0 % | 5.0 % | 23.3 % | 0.0 % | 1.7 % | 0.0 % | 0.0 % | 0.0 % | 6.7 % | 94.9 % | 69.7 % | 1.2 % | 0.4 % |

Head 0.86 MB; 5.7 µs a vector (numpy, one core)


### openclip-vit-h14-laion2b

| Level | Threshold | COCO-1k | art | babies | beach | breastfeeding | couples | food | medical | portraits | sport |
|---|---|---|---|---|---|---|---|---|---|---|---|
| low | 0.9866 | 0.1 % | 0.0 % | 0.0 % | 10.0 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 1.7 % |
| standard | 0.9852 | 0.1 % | 0.0 % | 1.7 % | 25.0 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 0.0 % | 5.0 % |
| high | 0.9843 | 0.1 % | 0.0 % | 3.3 % | 25.0 % | 0.0 % | 1.7 % | 1.7 % | 0.0 % | 0.0 % | 6.7 % |

Head 22.18 MB; 14.36 µs a vector (numpy, one core)

